//! Runs the timing guest built from this project's source using the Windows loader.

use crate::guest_abi::{HostServicesV1, ABI_VERSION};
use crate::{graphics_abi::Clear, pe, render::Offscreen};
use std::{ffi::c_void, fs::File, mem, os::windows::ffi::OsStrExt, path::Path, time::Instant};
use windows::{
    core::{s, PCSTR, PCWSTR},
    Win32::{
        Foundation::{FreeLibrary, HMODULE},
        System::LibraryLoader::{
            GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR,
            LOAD_LIBRARY_SEARCH_SYSTEM32,
        },
    },
};

type Entry = unsafe extern "system" fn(u32, *const HostServicesV1) -> u32;
type GraphicsEntry = unsafe extern "system" fn(*mut c_void, Clear) -> u32;
type RawProc = unsafe extern "system" fn() -> isize;
const TIMING_FIXTURE: &str = concat!(env!("OUT_DIR"), "/xbox_compat_timing_guest.dll");
const GRAPHICS_FIXTURE: &str = concat!(env!("OUT_DIR"), "/xbox_compat_graphics_guest.dll");

struct Module(HMODULE);

impl Module {
    fn fixture(path: &Path) -> Result<Self, String> {
        let path = path
            .canonicalize()
            .map_err(|err| format!("locating {}: {err}", path.display()))?;
        let wide: Vec<_> = path.as_os_str().encode_wide().chain([0]).collect();
        // SAFETY: Both callers pass fixed Cargo-built fixture paths. The path is
        // absolute and NUL terminated. Search only its build directory and System32.
        unsafe {
            LoadLibraryExW(
                PCWSTR(wide.as_ptr()),
                None,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32,
            )
        }
        .map(Self)
        .map_err(|err| format!("loading {}: {err}", path.display()))
    }

    fn entry(&self, name: PCSTR) -> Result<RawProc, String> {
        // SAFETY: This handle is live and callers provide NUL-terminated literals.
        unsafe { GetProcAddress(self.0, name) }.ok_or_else(|| {
            format!(
                "resolving the guest entry: {}",
                windows::core::Error::from_thread()
            )
        })
    }
}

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
    let module = Module::fixture(Path::new(TIMING_FIXTURE))?;
    let address = module.entry(s!("xbox_compat_timing_guest"))?;
    // SAFETY: This is the export compiled from fixtures/timing_guest.rs.
    let entry = unsafe { mem::transmute::<RawProc, Entry>(address) };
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

struct Graphics {
    renderer: Offscreen,
    requested: Option<u32>,
    error: Option<String>,
}

unsafe extern "system" fn clear_rgba(context: *mut c_void, packed: u32) -> u32 {
    // SAFETY: The guest calls this synchronously with the host's live context.
    let graphics = unsafe { &mut *context.cast::<Graphics>() };
    if graphics.requested.replace(packed).is_some() {
        graphics.error = Some("guest requested more than one clear".into());
        return 1;
    }
    match graphics
        .renderer
        .clear(packed.to_be_bytes().map(|n| f32::from(n) / 255.0))
    {
        Ok(()) => 0,
        Err(err) => {
            graphics.error = Some(err.to_string());
            1
        }
    }
}

pub fn graphics_smoke() -> Result<(), String> {
    let path = Path::new(GRAPHICS_FIXTURE);
    let image = File::open(path)
        .and_then(|mut file| pe::read(&mut file))
        .map_err(|err| format!("inspecting the graphics guest: {err}"))?;
    let has_import = image.imports.iter().any(|library| {
        library.name.eq_ignore_ascii_case("xbox_compat_graphics_imports.dll")
            && library.symbols.iter().any(|symbol| {
                matches!(symbol, pe::Symbol::Name(name) if name == "xbox_compat_clear_rgba")
            })
    });
    if !has_import {
        return Err("graphics guest is missing the named clear import".into());
    }

    let module = Module::fixture(path)?;
    let address = module.entry(s!("xbox_compat_graphics_guest"))?;
    // SAFETY: The export is compiled from fixtures/graphics_guest.rs.
    let entry = unsafe { mem::transmute::<RawProc, GraphicsEntry>(address) };
    let mut graphics = Graphics {
        renderer: Offscreen::new().map_err(|err| format!("creating the D3D12 renderer: {err}"))?,
        requested: None,
        error: None,
    };
    // SAFETY: The module and context remain live during this synchronous call.
    let status = unsafe { entry(std::ptr::from_mut(&mut graphics).cast(), clear_rgba) };
    if let Some(error) = graphics.error {
        return Err(format!("clearing the render target: {error}"));
    }
    if status != 0 || graphics.requested != Some(0x4080_c0ff) {
        return Err(format!(
            "graphics guest returned {status} with request {:?}",
            graphics.requested
        ));
    }
    println!("Named PE import resolved: xbox_compat_clear_rgba");
    println!("Guest RGBA 0x4080c0ff clear completed on the Direct3D 12 queue");
    Ok(())
}
