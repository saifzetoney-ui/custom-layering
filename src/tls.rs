//! Static TLS for manually mapped images.
//!
//! Compiled x64 code finds its TLS block at `gs:[0x58][_tls_index]`. Only the
//! Windows loader can add an index to that per-thread vector and keep it
//! filled on every thread, so the host borrows one: it writes a copy of the
//! carrier DLL (`fixtures/tls_carrier.rs`) whose template is the mapped
//! image's template, loads it, and stores the carrier's index in the image's
//! `_tls_index`. Windows then gives every existing and future thread a block
//! initialized from that template and frees it when the thread exits.
//!
//! Once enabled, the carrier forwards thread attach and detach (and process
//! detach when it unloads) to the image's TLS callbacks.

use crate::pe;
use std::{
    ffi::c_void,
    fs,
    io::{self, Cursor, Write},
    ops::Range,
    path::PathBuf,
    sync::atomic::{AtomicU32, Ordering},
};
use windows::core::{s, HSTRING, PCSTR};
use windows::Win32::Foundation::{FreeLibrary, HMODULE};
use windows::Win32::System::{
    LibraryLoader::{GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_FLAGS},
    Memory::{VirtualProtect, PAGE_PROTECTION_FLAGS, PAGE_READWRITE},
};

const CARRIER: &str = concat!(env!("OUT_DIR"), "/xbox_compat_tls_carrier.dll");
const CARRIER_PREFIX: &str = "xbox_compat_tls_";
const SCN_EXECUTE: u32 = 0x2000_0000;
const MAX_CALLBACKS: usize = 4096;
pub const DLL_PROCESS_ATTACH: u32 = 1;

type Callback = unsafe extern "system" fn(*mut c_void, u32, *mut c_void);
type Notify = unsafe extern "system" fn(*mut c_void, u32);
type CarrierIndex = unsafe extern "system" fn() -> u32;
type CarrierReserve = unsafe extern "system" fn() -> usize;
pub type CarrierSetNotify = unsafe extern "system" fn(*mut c_void, *mut c_void);
/// The game-run launcher's own TLS, which Windows put at index 0. Layout
/// shared with `SlotZero` in `fixtures/launcher.rs`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SlotZero {
    pub index: u32,
    pub reserve: usize,
    pub template: *mut u8,
    pub set_notify: CarrierSetNotify,
}

// SAFETY: The template pointer is the launcher's static TLS reserve, which
// lives for the whole process.
unsafe impl Send for SlotZero {}

static SLOT_ZERO: std::sync::Mutex<Option<SlotZero>> = std::sync::Mutex::new(None);

/// Hands the launcher's index-0 TLS to the next image that needs TLS.
/// MSVC-compiled EXE code reads slot 0 directly, so a game image must get it.
pub fn offer_slot_zero(slot: SlotZero) {
    *SLOT_ZERO.lock().unwrap_or_else(|p| p.into_inner()) = Some(slot);
}

fn take_slot_zero() -> Option<SlotZero> {
    SLOT_ZERO.lock().unwrap_or_else(|p| p.into_inner()).take()
}

/// Every loaded module with a static TLS directory and the index Windows
/// gave it, read from each module's `_tls_index`.
pub fn static_tls_modules() -> Vec<(String, u32)> {
    use windows::Win32::System::{
        LibraryLoader::GetModuleFileNameW, ProcessStatus::K32EnumProcessModules,
        Threading::GetCurrentProcess,
    };
    let mut modules = vec![HMODULE::default(); 1024];
    let mut needed = 0;
    // SAFETY: The buffer holds `modules.len()` handles.
    let listed = unsafe {
        K32EnumProcessModules(
            GetCurrentProcess(),
            modules.as_mut_ptr(),
            size_of_val(modules.as_slice()) as u32,
            &mut needed,
        )
    };
    if !listed.as_bool() {
        return Vec::new();
    }
    modules.truncate((needed as usize / size_of::<HMODULE>()).min(modules.len()));
    let mut found = Vec::new();
    for module in modules {
        let base = module.0 as usize;
        // SAFETY: A loaded module's headers are mapped and readable, and a
        // TLS directory's index field points into the module.
        let index = unsafe {
            let read32 = |at: usize| (at as *const u32).read_unaligned();
            let optional = base + read32(base + 0x3c) as usize + 24;
            if (optional as *const u16).read_unaligned() != 0x20b || read32(optional + 108) <= 9 {
                continue;
            }
            let tls = read32(optional + 112 + 9 * 8) as usize;
            if tls == 0 {
                continue;
            }
            let index_va = ((base + tls + 16) as *const u64).read_unaligned() as usize;
            if index_va == 0 {
                continue;
            }
            read32(index_va)
        };
        let mut path = [0u16; 260];
        // SAFETY: The buffer is writable.
        let len = unsafe { GetModuleFileNameW(Some(module), &mut path) } as usize;
        let path = String::from_utf16_lossy(&path[..len]);
        let name = path
            .rsplit(std::path::MAIN_SEPARATOR)
            .next()
            .unwrap_or(&path);
        found.push((name.to_owned(), index));
    }
    found.sort_by_key(|&(_, index)| index);
    found
}

/// This thread's TLS block for `index`, found the way compiled code finds it.
fn current_block(index: u32) -> *mut u8 {
    let vector: *const *mut u8;
    // SAFETY: gs:[0x58] is TEB.ThreadLocalStoragePointer on x64 Windows.
    unsafe {
        std::arch::asm!("mov {}, gs:[0x58]", out(reg) vector, options(nostack, readonly, preserves_flags));
        *vector.add(index as usize)
    }
}

/// An image's TLS directory, read from its relocated bytes. Offsets are RVAs.
pub struct Layout {
    pub template: Range<usize>,
    pub zero_fill: u32,
    pub index: usize,
    pub callbacks: Vec<usize>,
    pub characteristics: u32,
}

impl Layout {
    pub fn read(image: &pe::Image, bytes: &[u8], base: u64) -> io::Result<Option<Self>> {
        let Some((address, size)) = image.tls else {
            return Ok(None);
        };
        let start = address as usize;
        let header = bytes
            .get(start..start + 40)
            .filter(|_| size >= 40)
            .ok_or_else(|| invalid("TLS directory is outside the image"))?;
        let field =
            |offset: usize| u64::from_le_bytes(header[offset..offset + 8].try_into().unwrap());
        let rva = |va: u64, len: usize| {
            let rva = usize::try_from(va.checked_sub(base)?).ok()?;
            (rva.checked_add(len)? <= bytes.len()).then_some(rva)
        };

        let (data_start, data_end) = (field(0), field(8));
        let template = if data_start == 0 && data_end == 0 {
            0..0
        } else {
            let len = usize::try_from(data_end.checked_sub(data_start).unwrap_or(u64::MAX))
                .map_err(|_| invalid("TLS template end precedes its start"))?;
            let start =
                rva(data_start, len).ok_or_else(|| invalid("TLS template is outside the image"))?;
            start..start + len
        };
        let index = rva(field(16), 4).ok_or_else(|| invalid("TLS index is outside the image"))?;

        let mut callbacks = Vec::new();
        if field(24) != 0 {
            let mut slot = rva(field(24), 8)
                .ok_or_else(|| invalid("TLS callback array is outside the image"))?;
            loop {
                let entry = bytes
                    .get(slot..slot + 8)
                    .ok_or_else(|| invalid("unterminated TLS callback array"))?;
                let callback = u64::from_le_bytes(entry.try_into().unwrap());
                if callback == 0 {
                    break;
                }
                let callback = rva(callback, 1)
                    .filter(|&rva| in_code(image, rva))
                    .ok_or_else(|| invalid("TLS callback is outside executable sections"))?;
                if callbacks.len() == MAX_CALLBACKS {
                    return Err(invalid("too many TLS callbacks"));
                }
                callbacks.push(callback);
                slot += 8;
            }
        }
        Ok(Some(Self {
            template,
            zero_fill: u32::from_le_bytes(header[32..36].try_into().unwrap()),
            index,
            callbacks,
            characteristics: u32::from_le_bytes(header[36..40].try_into().unwrap()),
        }))
    }

    /// Alignment requested by the directory's IMAGE_SCN_ALIGN_* bits.
    pub fn alignment(&self) -> Option<usize> {
        match (self.characteristics >> 20) & 0xf {
            0 => None,
            bits => Some(1 << (bits - 1)),
        }
    }
}

fn in_code(image: &pe::Image, rva: usize) -> bool {
    image.sections.iter().any(|section| {
        let start = section.address as usize;
        section.characteristics & SCN_EXECUTE != 0
            && rva >= start
            && rva < start + section.virtual_size as usize
    })
}

/// Image base and callback RVAs the carrier's notifications run.
struct Callbacks {
    base: usize,
    rvas: Vec<usize>,
}

impl Callbacks {
    /// # Safety
    /// Every RVA must be a TLS callback of the image mapped at `base`, and
    /// that image must be ready to run.
    unsafe fn run(&self, reason: u32) {
        for &rva in &self.rvas {
            // SAFETY: Layout::read checked each callback lies in code, and
            // the caller vouches the image can run.
            unsafe {
                let callback: Callback = std::mem::transmute(self.base + rva);
                callback(self.base as *mut c_void, reason, std::ptr::null_mut());
            }
        }
    }
}

unsafe extern "system" fn notify(context: *mut c_void, reason: u32) {
    // SAFETY: `context` is the Callbacks box a Carrier keeps alive until after
    // FreeLibrary returns, so no notification outlives it.
    unsafe { (*context.cast::<Callbacks>()).run(reason) }
}

/// A loaded carrier copy. Dropping it unloads the module and deletes the file.
struct CarrierFile {
    module: HMODULE,
    path: PathBuf,
}

impl Drop for CarrierFile {
    fn drop(&mut self) {
        // SAFETY: The module was loaded by `Carrier::load`.
        let _ = unsafe { FreeLibrary(self.module) };
        let _ = fs::remove_file(&self.path);
    }
}

/// A loaded, patched copy of the carrier DLL that owns one TLS index.
pub struct Carrier {
    // Declared first so it drops first: FreeLibrary delivers process detach
    // to the image's callbacks while `forwarding` is still alive. None for
    // the launcher's own index-0 TLS.
    _file: Option<CarrierFile>,
    index: u32,
    set_notify: CarrierSetNotify,
    forwarding: Option<Box<Callbacks>>,
}

static NEXT_CARRIER: AtomicU32 = AtomicU32::new(0);

impl Carrier {
    /// Writes a carrier copy whose template is `template` followed by
    /// `zero_fill` zero bytes, and loads it.
    ///
    /// In a game-run launcher process the launcher's own index-0 TLS is used
    /// instead: its template is overwritten in memory.
    pub fn load(template: &[u8], zero_fill: u32) -> io::Result<Self> {
        if let Some(slot) = take_slot_zero() {
            return Self::adopt(slot, template, zero_fill);
        }
        let mut dll = fs::read(CARRIER)?;
        let reserve = carrier_template(&dll)?;
        let needed = template.len() as u64 + u64::from(zero_fill);
        if needed > reserve.len() as u64 {
            return Err(invalid(format!(
                "TLS template needs {needed} bytes; the carrier reserves {}",
                reserve.len()
            )));
        }
        dll[reserve.clone()].fill(0);
        dll[reserve.start..reserve.start + template.len()].copy_from_slice(template);

        let directory = std::env::temp_dir().join("xbox-compat-tls");
        fs::create_dir_all(&directory)?;
        remove_stale_carriers(&directory);
        let path = directory.join(format!(
            "{CARRIER_PREFIX}{}_{}.dll",
            std::process::id(),
            NEXT_CARRIER.fetch_add(1, Ordering::Relaxed)
        ));
        fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&path)?
            .write_all(&dll)?;

        // SAFETY: The path names the carrier copy written above. It has no
        // imports, so the full path is the only file the loader opens.
        let module = match unsafe {
            LoadLibraryExW(
                &HSTRING::from(path.as_os_str()),
                None,
                LOAD_LIBRARY_FLAGS(0),
            )
        } {
            Ok(module) => module,
            Err(err) => {
                let _ = fs::remove_file(&path);
                return Err(io::Error::other(err));
            }
        };
        let file = CarrierFile { module, path };

        let index: CarrierIndex = export(file.module, s!("xbox_compat_carrier_index"))?;
        let reserved: CarrierReserve = export(file.module, s!("xbox_compat_carrier_reserve"))?;
        let set_notify = export(file.module, s!("xbox_compat_carrier_set_notify"))?;
        // SAFETY: The exports have these signatures in the carrier source.
        let (index, reserved) = unsafe { (index(), reserved()) };
        if reserved != reserve.len() {
            return Err(invalid("carrier reserve does not match its TLS directory"));
        }
        Ok(Self {
            _file: Some(file),
            index,
            set_notify,
            forwarding: None,
        })
    }

    /// Takes over the launcher's own TLS at index 0. Windows copies a new
    /// thread's block from the launcher's template in memory, so writing the
    /// image's template there covers every thread started from now on. This
    /// thread's block already exists and is written too. Threads Windows
    /// started earlier (loader workers) keep the launcher's zero template;
    /// the launcher starts none of its own.
    fn adopt(slot: SlotZero, template: &[u8], zero_fill: u32) -> io::Result<Self> {
        if slot.index != 0 {
            return Err(invalid(format!(
                "the launcher's TLS has index {}, not 0",
                slot.index
            )));
        }
        let needed = template.len() as u64 + u64::from(zero_fill);
        if needed > slot.reserve as u64 {
            return Err(invalid(format!(
                "TLS template needs {needed} bytes; the launcher reserves {}",
                slot.reserve
            )));
        }
        let mut old = PAGE_PROTECTION_FLAGS(0);
        // SAFETY: The template is `reserve` bytes of the launcher's image,
        // and this thread's index-0 block is a copy of it.
        unsafe {
            VirtualProtect(slot.template.cast(), slot.reserve, PAGE_READWRITE, &mut old)
                .map_err(io::Error::other)?;
            let bytes = std::slice::from_raw_parts_mut(slot.template, slot.reserve);
            bytes.fill(0);
            bytes[..template.len()].copy_from_slice(template);
            std::ptr::copy_nonoverlapping(slot.template, current_block(0), slot.reserve);
            VirtualProtect(slot.template.cast(), slot.reserve, old, &mut old)
                .map_err(io::Error::other)?;
        }
        Ok(Self {
            _file: None,
            index: 0,
            set_notify: slot.set_notify,
            forwarding: None,
        })
    }

    pub fn index(&self) -> u32 {
        self.index
    }

    /// Runs the image's callbacks with DLL_PROCESS_ATTACH on this thread,
    /// then forwards later thread attach and detach notifications.
    ///
    /// # Safety
    /// `base` must be the sealed image these callbacks belong to, with its
    /// imports bound and `_tls_index` set to this carrier's index.
    pub unsafe fn attach(&mut self, base: usize, rvas: Vec<usize>) {
        let callbacks = Box::new(Callbacks { base, rvas });
        // SAFETY: The caller vouches for the image.
        unsafe { callbacks.run(DLL_PROCESS_ATTACH) };
        let context = (&raw const *callbacks).cast_mut().cast();
        let notify: Notify = notify;
        // SAFETY: The context box lives in `self` until after FreeLibrary.
        unsafe { (self.set_notify)(notify as *mut c_void, context) };
        self.forwarding = Some(callbacks);
    }
}

fn export<T: Copy>(module: HMODULE, name: PCSTR) -> io::Result<T> {
    // SAFETY: The module is loaded and the name is NUL-terminated.
    let procedure = unsafe { GetProcAddress(module, name) }
        .ok_or_else(|| invalid("carrier export is missing"))?;
    assert_eq!(size_of::<T>(), size_of_val(&procedure));
    // SAFETY: T is the function-pointer type of this export.
    Ok(unsafe { std::mem::transmute_copy(&procedure) })
}

/// File range of the carrier's TLS template.
fn carrier_template(dll: &[u8]) -> io::Result<Range<usize>> {
    let image = pe::read(&mut Cursor::new(dll))?;
    let (address, _) = image
        .tls
        .filter(|&(_, size)| size >= 40)
        .ok_or_else(|| invalid("carrier has no TLS directory"))?;
    let at = |address: u32, size: u32| {
        image
            .file_offset(address, size)
            .and_then(|offset| usize::try_from(offset).ok())
            .ok_or_else(|| invalid("carrier TLS data is not file-backed"))
    };
    let directory = at(address, 40)?;
    let field = |offset: usize| {
        u64::from_le_bytes(
            dll[directory + offset..directory + offset + 8]
                .try_into()
                .unwrap(),
        )
    };
    let start = field(0)
        .checked_sub(image.image_base)
        .and_then(|rva| u32::try_from(rva).ok());
    let len = field(8)
        .checked_sub(field(0))
        .and_then(|len| u32::try_from(len).ok());
    let (Some(start), Some(len)) = (start, len) else {
        return Err(invalid("carrier TLS template range is invalid"));
    };
    let offset = at(start, len)?;
    Ok(offset..offset + len as usize)
}

/// Deletes carrier copies other processes left behind. This process's own
/// copies are deleted by `CarrierFile`, and one may be between write and
/// load on another thread. Windows refuses to delete a copy a live process
/// still has loaded, so those stay.
fn remove_stale_carriers(directory: &std::path::Path) {
    let Ok(entries) = fs::read_dir(directory) else {
        return;
    };
    let own = format!("{CARRIER_PREFIX}{}_", std::process::id());
    for entry in entries.flatten() {
        let name = entry.file_name();
        let name = name.to_string_lossy();
        if name.starts_with(CARRIER_PREFIX) && name.ends_with(".dll") && !name.starts_with(&own) {
            let _ = fs::remove_file(entry.path());
        }
    }
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

#[cfg(test)]
mod tests {
    use super::*;

    /// This thread's block for TLS index `index`, read the way compiled code does.
    fn block(index: u32) -> *const u8 {
        let vector: *const *const u8;
        // SAFETY: gs:[0x58] is TEB.ThreadLocalStoragePointer on x64 Windows.
        unsafe {
            std::arch::asm!("mov {}, gs:[0x58]", out(reg) vector, options(nostack, readonly));
            *vector.add(index as usize)
        }
    }

    #[test]
    fn carrier_blocks_start_with_the_template_on_old_and_new_threads() {
        let template: Vec<u8> = (1..=32).collect();
        let carrier = Carrier::load(&template, 16).unwrap();
        let index = carrier.index();
        let read = move || {
            // SAFETY: The carrier is loaded, so this thread has a block of
            // template plus zero-fill bytes at its index.
            unsafe { std::slice::from_raw_parts(block(index), 48).to_vec() }
        };
        let mut expected = template.clone();
        expected.resize(48, 0);
        assert_eq!(read(), expected, "existing thread");
        assert_eq!(
            std::thread::spawn(read).join().unwrap(),
            expected,
            "new thread"
        );
    }
}
