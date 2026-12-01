//! Named traps for imports that neither the host nor Windows supplies.
//!
//! Each unresolved import gets its own 32-byte stub that passes its index
//! and the caller's return address to one handler, so a run that reaches
//! one reports `library!name` and the calling code, then ends the process.

use std::{
    ffi::c_void,
    io,
    ops::Range,
    sync::{Mutex, MutexGuard},
};
use windows::Win32::System::{
    Diagnostics::Debug::FlushInstructionCache,
    Memory::{
        VirtualAlloc, VirtualFree, VirtualProtect, MEM_COMMIT, MEM_RELEASE, MEM_RESERVE,
        PAGE_EXECUTE_READ, PAGE_PROTECTION_FLAGS, PAGE_READWRITE,
    },
    Threading::{GetCurrentProcess, TerminateProcess},
};

const STUB: usize = 32;
/// Process exit code after a trap fires.
pub const TRAP_EXIT_CODE: u32 = 0xC0DE_0001;

struct Trap {
    import: String,
    address: usize,
    image: (usize, usize),
    preferred_base: u64,
}

static TRAPS: Mutex<Vec<Trap>> = Mutex::new(Vec::new());

/// Executable stubs for one image. Dropping it frees them, so it must live
/// as long as the image can call them.
pub struct Stubs {
    base: *mut c_void,
    /// This page's entries in TRAPS.
    entries: Range<usize>,
}

impl Drop for Stubs {
    fn drop(&mut self) {
        // A later page can reuse these addresses, so forget them first.
        for trap in &mut lock()[self.entries.clone()] {
            trap.address = 0;
        }
        // SAFETY: `build` allocated this region with VirtualAlloc.
        let _ = unsafe { VirtualFree(self.base, 0, MEM_RELEASE) };
    }
}

/// Image range and preferred base used to print trap callers as RVAs.
pub struct ImageInfo {
    pub base: usize,
    pub size: usize,
    pub preferred_base: u64,
}

/// Builds one stub per import name (`library!name`) and returns their
/// addresses in the same order.
pub fn build(imports: Vec<String>, image: &ImageInfo) -> io::Result<(Stubs, Vec<usize>)> {
    let size = (imports.len() * STUB).max(1);
    // SAFETY: Committing fresh pages has no preconditions.
    let base = unsafe { VirtualAlloc(None, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) };
    if base.is_null() {
        return Err(io::Error::last_os_error());
    }
    let mut stubs = Stubs {
        base,
        entries: 0..0,
    };
    let handler = handler as *const () as usize as u64;

    let mut traps = lock();
    let first = traps.len();
    let mut addresses = Vec::with_capacity(imports.len());
    for (i, import) in imports.into_iter().enumerate() {
        let index = u32::try_from(traps.len()).map_err(io::Error::other)?;
        let address = base as usize + i * STUB;
        let mut code = [0xcc; STUB];
        code[..4].copy_from_slice(&[0x48, 0x8b, 0x14, 0x24]); // mov rdx, [rsp]
        code[4] = 0xb9; // mov ecx, imm32
        code[5..9].copy_from_slice(&index.to_le_bytes());
        code[9..15].copy_from_slice(&[0xff, 0x25, 0, 0, 0, 0]); // jmp [rip]
        code[15..23].copy_from_slice(&handler.to_le_bytes());
        // SAFETY: The stub lies inside the region committed above.
        unsafe { std::ptr::copy_nonoverlapping(code.as_ptr(), address as *mut u8, STUB) };
        traps.push(Trap {
            import,
            address,
            image: (image.base, image.size),
            preferred_base: image.preferred_base,
        });
        addresses.push(address);
        stubs.entries = first..traps.len();
    }
    drop(traps);

    let mut old = PAGE_PROTECTION_FLAGS(0);
    // SAFETY: The region is ours and fully written.
    unsafe {
        VirtualProtect(base, size, PAGE_EXECUTE_READ, &mut old).map_err(io::Error::other)?;
        FlushInstructionCache(GetCurrentProcess(), Some(base), size).map_err(io::Error::other)?;
    }
    Ok((stubs, addresses))
}

/// The import a trap stub stands for, if `address` is one.
#[cfg_attr(not(test), allow(dead_code))]
pub fn import_at(address: usize) -> Option<String> {
    lock()
        .iter()
        .find(|trap| trap.address != 0 && trap.address == address)
        .map(|trap| trap.import.clone())
}

unsafe extern "system" fn handler(index: u32, caller: usize) -> ! {
    let report = lock().get(index as usize).map(|trap| {
        let (base, size) = trap.image;
        let site = match caller.checked_sub(base).filter(|&rva| rva < size) {
            Some(rva) => format!(
                "image+0x{rva:x} (0x{:x} at the preferred base)",
                trap.preferred_base + rva as u64
            ),
            None => format!("0x{caller:x}"),
        };
        format!("{} called from {site}", trap.import)
    });
    eprintln!(
        "Unimplemented import: {}",
        report.unwrap_or_else(|| format!("trap {index}"))
    );
    terminate()
}

pub(crate) fn terminate() -> ! {
    // TerminateProcess skips DLL detach and atexit, which would run more
    // image code through the TLS carrier and the shared CRT.
    // SAFETY: Ending the current process has no preconditions.
    unsafe {
        let _ = TerminateProcess(GetCurrentProcess(), TRAP_EXIT_CODE);
    }
    std::process::abort()
}

fn lock() -> MutexGuard<'static, Vec<Trap>> {
    TRAPS
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn builds_one_named_stub_per_import() {
        let image = ImageInfo {
            base: 0x1000,
            size: 0x1000,
            preferred_base: 0x1_4000_0000,
        };
        let names = vec!["a.dll!One".to_owned(), "b.dll!Two".to_owned()];
        let (_stubs, addresses) = build(names, &image).unwrap();
        assert_eq!(addresses[1] - addresses[0], STUB);
        assert_eq!(import_at(addresses[1]).as_deref(), Some("b.dll!Two"));
        // SAFETY: The stubs stay mapped while `_stubs` lives.
        let code = unsafe { std::slice::from_raw_parts(addresses[0] as *const u8, 15) };
        assert_eq!(code[..5], [0x48, 0x8b, 0x14, 0x24, 0xb9]);
        assert_eq!(code[9..11], [0xff, 0x25]);
    }
}
