//! Process identity for a game running inside the launcher.
//!
//! Windows thinks the launcher is the process executable, but the game
//! expects to be it. `GetModuleHandle(NULL)` must return the game image and
//! `GetModuleFileName(NULL)` its real path, which is also how it finds its
//! data folder. Loading `xgameruntime.dll` returns the layer DLL, which
//! exports the runtime entry points (`src/xgameruntime.rs`). Every other
//! call goes to Windows unchanged.

use crate::loader::HostImport;
use std::{
    ffi::c_void,
    sync::{Mutex, MutexGuard, OnceLock},
};

const LOADER_2_0: &str = "api-ms-win-core-libraryloader-l1-2-0.dll";
const LOADER_2_1: &str = "api-ms-win-core-libraryloader-l1-2-1.dll";
const RUNTIME_DLL: &str = "xgameruntime.dll";
const ERROR_INSUFFICIENT_BUFFER: u32 = 122;

struct Game {
    base: usize,
    path: Vec<u16>,
    run_dir: std::path::PathBuf,
}

static GAME: Mutex<Option<Game>> = Mutex::new(None);

/// Records the running game image, before any of its code runs.
pub fn set_game(base: usize, path: &std::path::Path, run_dir: &std::path::Path) {
    use std::os::windows::ffi::OsStrExt;
    let path = path.as_os_str().encode_wide().collect();
    let run_dir = run_dir.to_path_buf();
    *lock() = Some(Game {
        base,
        path,
        run_dir,
    });
}

/// The game-run working directory, where host-provided storage lives.
pub fn run_dir() -> Option<std::path::PathBuf> {
    lock().as_ref().map(|game| game.run_dir.clone())
}

/// The game's install folder, as UTF-16 without a trailing separator.
pub fn game_folder() -> Option<Vec<u16>> {
    let game = lock();
    let path = &game.as_ref()?.path;
    let end = path.iter().rposition(|&c| c == u16::from(b'\\'))?;
    Some(path[..end].to_vec())
}

fn lock() -> MutexGuard<'static, Option<Game>> {
    GAME.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

pub fn imports() -> Vec<HostImport> {
    let entry = |library, name, address: usize| HostImport {
        library,
        name,
        address,
    };
    vec![
        entry(
            LOADER_2_0,
            "LoadLibraryExW",
            load_library_ex_w as *const () as usize,
        ),
        entry(
            LOADER_2_0,
            "LoadLibraryExA",
            load_library_ex_a as *const () as usize,
        ),
        entry(
            LOADER_2_1,
            "LoadLibraryW",
            load_library_w as *const () as usize,
        ),
        entry(
            LOADER_2_0,
            "GetModuleHandleW",
            module_handle_w as *const () as usize,
        ),
        entry(
            LOADER_2_0,
            "GetModuleHandleA",
            module_handle_a as *const () as usize,
        ),
        entry(
            LOADER_2_0,
            "GetModuleFileNameW",
            module_file_name_w as *const () as usize,
        ),
        entry(
            LOADER_2_0,
            "GetModuleFileNameA",
            module_file_name_a as *const () as usize,
        ),
    ]
}

// ---- Real Windows functions -------------------------------------------------

/// Address of `name` in a loaded system DLL. These are core kernel32 and
/// ucrtbase exports, present on every supported Windows.
pub(crate) fn resolve(module: &str, name: &str) -> usize {
    use windows::core::{HSTRING, PCSTR};
    use windows::Win32::System::LibraryLoader::{
        GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_SEARCH_SYSTEM32,
    };
    let name = std::ffi::CString::new(name).expect("export names have no NUL");
    // SAFETY: Loading a System32 DLL by name and reading one export.
    unsafe {
        let module = LoadLibraryExW(&HSTRING::from(module), None, LOAD_LIBRARY_SEARCH_SYSTEM32)
            .expect("system DLL loads");
        GetProcAddress(module, PCSTR(name.as_ptr().cast())).expect("system export exists") as usize
    }
}

/// A Windows function with signature `$ty`, resolved once.
macro_rules! real {
    ($module:literal, $name:literal, $ty:ty) => {{
        static ADDRESS: std::sync::OnceLock<usize> = std::sync::OnceLock::new();
        let address = *ADDRESS.get_or_init(|| $crate::process::resolve($module, $name));
        $crate::process::function::<$ty>(address)
    }};
}
pub(crate) use real;

/// Reinterprets an export address as the `unsafe extern` function pointer
/// type `F`. Calling it is still `unsafe`; `real!` pairs each address with
/// the export's documented signature.
pub(crate) fn function<F: Copy>(address: usize) -> F {
    assert_eq!(size_of::<F>(), size_of::<usize>());
    // SAFETY: F is a function-pointer type of pointer size, and the address
    // is a resolved export.
    unsafe { std::mem::transmute_copy(&address) }
}

type LoadLibraryExWFn = unsafe extern "system" fn(*const u16, *mut c_void, u32) -> *mut c_void;
type LoadLibraryExAFn = unsafe extern "system" fn(*const u8, *mut c_void, u32) -> *mut c_void;
type ModuleHandleWFn = unsafe extern "system" fn(*const u16) -> *mut c_void;
type ModuleHandleAFn = unsafe extern "system" fn(*const u8) -> *mut c_void;
type ModuleFileNameWFn = unsafe extern "system" fn(*mut c_void, *mut u16, u32) -> u32;
type ModuleFileNameAFn = unsafe extern "system" fn(*mut c_void, *mut u8, u32) -> u32;
type SetLastErrorFn = unsafe extern "system" fn(u32);

pub(crate) fn set_last_error(code: u32) {
    let set: SetLastErrorFn = real!("kernel32.dll", "SetLastError", SetLastErrorFn);
    // SAFETY: No preconditions.
    unsafe { set(code) }
}

// ---- Helpers ----------------------------------------------------------------

/// Copies a NUL-terminated UTF-16 string.
///
/// # Safety
/// `text` must be null or NUL-terminated.
pub(crate) unsafe fn wide(text: *const u16) -> Option<Vec<u16>> {
    if text.is_null() {
        return None;
    }
    // SAFETY: The caller guarantees a terminator.
    let len = (0..).take_while(|&i| unsafe { *text.add(i) } != 0).count();
    // SAFETY: `len` units precede the terminator.
    Some(unsafe { std::slice::from_raw_parts(text, len) }.to_vec())
}

/// Copies a NUL-terminated ANSI string as UTF-16 (ASCII is exact; other
/// bytes go through the system code page).
///
/// # Safety
/// `text` must be null or NUL-terminated.
pub(crate) unsafe fn ansi(text: *const u8) -> Option<Vec<u16>> {
    type MultiByteToWideCharFn =
        unsafe extern "system" fn(u32, u32, *const u8, i32, *mut u16, i32) -> i32;
    if text.is_null() {
        return None;
    }
    let convert = real!("kernel32.dll", "MultiByteToWideChar", MultiByteToWideCharFn);
    // SAFETY: -1 converts through the terminator; the second call writes at
    // most the length the first returned.
    unsafe {
        let len = convert(0, 0, text, -1, std::ptr::null_mut(), 0);
        if len <= 0 {
            return Some(Vec::new());
        }
        let mut out = vec![0u16; len as usize];
        convert(0, 0, text, -1, out.as_mut_ptr(), len);
        out.pop();
        Some(out)
    }
}

/// Final path component, lowercased (ASCII).
fn file_name(path: &[u16]) -> String {
    let start = path
        .iter()
        .rposition(|&c| c == u16::from(b'\\') || c == u16::from(b'/'))
        .map_or(0, |i| i + 1);
    String::from_utf16_lossy(&path[start..]).to_ascii_lowercase()
}

fn is_runtime(path: &[u16]) -> bool {
    let name = file_name(path);
    name == RUNTIME_DLL || name == RUNTIME_DLL.trim_end_matches(".dll")
}

/// The layer DLL, with its reference count raised as LoadLibrary would.
fn runtime_module() -> *mut c_void {
    use windows::Win32::Foundation::HMODULE;
    use windows::Win32::System::LibraryLoader::{
        GetModuleHandleExW, GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
    };
    let mut module = HMODULE::default();
    let anchor = crate::xgameruntime::QueryApiImpl as *const () as *const u16;
    // SAFETY: FROM_ADDRESS reads the pointer as an address in this module.
    let found = unsafe {
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            windows::core::PCWSTR(anchor),
            &mut module,
        )
    };
    if found.is_err() {
        return std::ptr::null_mut();
    }
    static LOGGED: OnceLock<()> = OnceLock::new();
    LOGGED.get_or_init(|| eprintln!("XGameRuntime: {RUNTIME_DLL} served by the layer"));
    module.0
}

fn is_game_name(name: &[u16]) -> bool {
    let game = lock();
    game.as_ref()
        .is_some_and(|game| file_name(&game.path) == file_name(name))
}

/// Copies `text` into a caller buffer of `size` units with Windows'
/// GetModuleFileName truncation rules.
fn copy_out<T: Copy + Default>(text: &[T], buffer: *mut T, size: u32) -> u32 {
    if buffer.is_null() || size == 0 {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    let size = size as usize;
    let len = text.len().min(size - 1);
    // SAFETY: The caller's buffer holds `size` units.
    unsafe {
        std::ptr::copy_nonoverlapping(text.as_ptr(), buffer, len);
        *buffer.add(len) = T::default();
    }
    if text.len() >= size {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return size as u32;
    }
    set_last_error(0);
    len as u32
}

// ---- Hooks --------------------------------------------------------------------

unsafe extern "system" fn load_library_ex_w(
    name: *const u16,
    file: *mut c_void,
    flags: u32,
) -> *mut c_void {
    // SAFETY: Windows contract: `name` is NUL-terminated.
    if unsafe { wide(name) }.is_some_and(|name| is_runtime(&name)) {
        return runtime_module();
    }
    let load = real!("kernel32.dll", "LoadLibraryExW", LoadLibraryExWFn);
    // SAFETY: Same arguments as the caller's.
    unsafe { load(name, file, flags) }
}

unsafe extern "system" fn load_library_ex_a(
    name: *const u8,
    file: *mut c_void,
    flags: u32,
) -> *mut c_void {
    // SAFETY: Windows contract: `name` is NUL-terminated.
    if unsafe { ansi(name) }.is_some_and(|name| is_runtime(&name)) {
        return runtime_module();
    }
    let load = real!("kernel32.dll", "LoadLibraryExA", LoadLibraryExAFn);
    // SAFETY: Same arguments as the caller's.
    unsafe { load(name, file, flags) }
}

unsafe extern "system" fn load_library_w(name: *const u16) -> *mut c_void {
    // SAFETY: Same contract as LoadLibraryExW with no flags.
    unsafe { load_library_ex_w(name, std::ptr::null_mut(), 0) }
}

unsafe extern "system" fn module_handle_w(name: *const u16) -> *mut c_void {
    // SAFETY: Windows contract: `name` is null or NUL-terminated.
    let name = unsafe { wide(name) };
    if name.as_deref().is_none_or(is_game_name) {
        if let Some(game) = lock().as_ref() {
            return game.base as *mut c_void;
        }
    }
    let get = real!("kernel32.dll", "GetModuleHandleW", ModuleHandleWFn);
    let name = name.map(|mut name| {
        name.push(0);
        name
    });
    // SAFETY: A NUL-terminated copy of the caller's argument, or null.
    unsafe { get(name.as_ref().map_or(std::ptr::null(), |n| n.as_ptr())) }
}

unsafe extern "system" fn module_handle_a(name: *const u8) -> *mut c_void {
    // SAFETY: Windows contract: `name` is null or NUL-terminated.
    if unsafe { ansi(name) }.as_deref().is_none_or(is_game_name) {
        if let Some(game) = lock().as_ref() {
            return game.base as *mut c_void;
        }
    }
    let get = real!("kernel32.dll", "GetModuleHandleA", ModuleHandleAFn);
    // SAFETY: Same argument as the caller's.
    unsafe { get(name) }
}

fn is_game_module(module: *mut c_void) -> Option<Vec<u16>> {
    let game = lock();
    let game = game.as_ref()?;
    (module.is_null() || module as usize == game.base).then(|| game.path.clone())
}

unsafe extern "system" fn module_file_name_w(
    module: *mut c_void,
    buffer: *mut u16,
    size: u32,
) -> u32 {
    if let Some(path) = is_game_module(module) {
        return copy_out(&path, buffer, size);
    }
    let get = real!("kernel32.dll", "GetModuleFileNameW", ModuleFileNameWFn);
    // SAFETY: Same arguments as the caller's.
    unsafe { get(module, buffer, size) }
}

unsafe extern "system" fn module_file_name_a(
    module: *mut c_void,
    buffer: *mut u8,
    size: u32,
) -> u32 {
    if let Some(path) = is_game_module(module) {
        // Install paths here are ASCII; anything else becomes '?'.
        let bytes: Vec<u8> = path
            .iter()
            .map(|&c| if c < 0x80 { c as u8 } else { b'?' })
            .collect();
        return copy_out(&bytes, buffer, size);
    }
    let get = real!("kernel32.dll", "GetModuleFileNameA", ModuleFileNameAFn);
    // SAFETY: Same arguments as the caller's.
    unsafe { get(module, buffer, size) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn recognises_the_runtime_dll_by_file_name() {
        let w = |s: &str| s.encode_utf16().collect::<Vec<_>>();
        assert!(is_runtime(&w("xgameruntime.dll")));
        assert!(is_runtime(&w("C:\\Windows\\System32\\XGameRuntime.DLL")));
        assert!(is_runtime(&w("xgameruntime")));
        assert!(!is_runtime(&w("xgameruntime2.dll")));
    }

    #[test]
    fn truncates_like_get_module_file_name() {
        let text: Vec<u16> = "C:\\a\\b.exe".encode_utf16().collect();
        let mut small = [0u16; 4];
        assert_eq!(copy_out(&text, small.as_mut_ptr(), 4), 4);
        assert_eq!(small, [b'C' as u16, b':' as u16, b'\\' as u16, 0]);
        let mut big = [0u16; 32];
        assert_eq!(copy_out(&text, big.as_mut_ptr(), 32), text.len() as u32);
        assert_eq!(&big[..text.len()], text.as_slice());
    }
}
