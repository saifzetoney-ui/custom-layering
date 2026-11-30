//! Reports faults while a mapped game runs.
//!
//! A vectored handler sees each exception first, on the faulting thread,
//! even if the game installs its own unhandled-exception filter. It prints
//! the fault and a stack walk for fatal exception codes, then lets normal
//! handling continue, so the game's own handlers still run.

use std::{
    ffi::c_void,
    sync::atomic::{AtomicU32, AtomicU64, AtomicUsize, Ordering},
};
use windows::Win32::Foundation::HMODULE;
use windows::Win32::System::{
    Diagnostics::Debug::{
        AddVectoredExceptionHandler, RtlCaptureContext, RtlLookupFunctionEntry, RtlVirtualUnwind,
        CONTEXT, EXCEPTION_POINTERS, UNW_FLAG_NHANDLER,
    },
    LibraryLoader::{
        GetModuleFileNameW, GetModuleHandleExW, GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
    },
    Threading::GetCurrentThreadStackLimits,
};

const MAX_REPORTS: u32 = 8;
const MAX_FRAMES: usize = 24;
const CONTINUE_SEARCH: i32 = 0;

static BASE: AtomicUsize = AtomicUsize::new(0);
static SIZE: AtomicUsize = AtomicUsize::new(0);
static PREFERRED: AtomicU64 = AtomicU64::new(0);
static REPORTS: AtomicU32 = AtomicU32::new(0);
static CONTINUE_ASSERTS: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
static ASSERTS: std::sync::Mutex<std::collections::BTreeSet<usize>> =
    std::sync::Mutex::new(std::collections::BTreeSet::new());
const CONTINUE_EXECUTION: i32 = -1;

/// Starts reporting faults, naming addresses inside the image at `base`.
///
/// With `continue_asserts`, a one-byte `int 3` inside the image (how the
/// game's asserts break into a debugger) is logged once per address and
/// stepped over, as a developer pressing "continue" would.
pub fn install(base: usize, size: usize, preferred_base: u64, continue_asserts: bool) {
    CONTINUE_ASSERTS.store(continue_asserts, Ordering::SeqCst);
    BASE.store(base, Ordering::SeqCst);
    SIZE.store(size, Ordering::SeqCst);
    PREFERRED.store(preferred_base, Ordering::SeqCst);
    // SAFETY: The handler is a plain function that lives for the process.
    unsafe { AddVectoredExceptionHandler(1, Some(handler)) };
}

/// The running image as recorded by `install`, for trap stubs built later.
pub(crate) fn image_info() -> crate::traps::ImageInfo {
    crate::traps::ImageInfo {
        base: BASE.load(Ordering::SeqCst),
        size: SIZE.load(Ordering::SeqCst),
        preferred_base: PREFERRED.load(Ordering::SeqCst),
    }
}

fn name(code: u32) -> Option<&'static str> {
    Some(match code {
        0xC000_0005 => "access violation",
        0xC000_001D => "illegal instruction",
        0xC000_0096 => "privileged instruction",
        0xC000_0094 => "integer divide by zero",
        0xC000_0095 => "integer overflow",
        0xC000_00FD => "stack overflow",
        0xC000_0025 => "noncontinuable exception",
        0x8000_0003 => "breakpoint",
        0xE06D_7363 => "C++ exception",
        _ => return None,
    })
}

unsafe extern "system" fn handler(info: *mut EXCEPTION_POINTERS) -> i32 {
    // SAFETY: Windows passes valid exception pointers.
    let (record, context) = unsafe { (&*(*info).ExceptionRecord, &mut *(*info).ContextRecord) };
    let code = record.ExceptionCode.0 as u32;
    if code == 0x8000_0003 && CONTINUE_ASSERTS.load(Ordering::SeqCst) {
        let address = context.Rip as usize;
        let base = BASE.load(Ordering::SeqCst);
        let inside = address
            .checked_sub(base)
            .is_some_and(|rva| rva < SIZE.load(Ordering::SeqCst));
        // SAFETY: Rip is inside the mapped image, which is readable.
        if inside && unsafe { *(address as *const u8) } == 0xcc {
            let first = ASSERTS
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .insert(address);
            if first {
                let frames: Vec<String> = walk(*context)
                    .into_iter()
                    .skip(1)
                    .take(3)
                    .map(describe)
                    .collect();
                eprintln!(
                    "Assert at {} continued; from {}",
                    describe(address),
                    frames.join(" <- ")
                );
            }
            context.Rip += 1;
            return CONTINUE_EXECUTION;
        }
    }
    let Some(name) = name(code) else {
        return CONTINUE_SEARCH;
    };
    if REPORTS.fetch_add(1, Ordering::SeqCst) >= MAX_REPORTS {
        return CONTINUE_SEARCH;
    }

    let mut text = format!(
        "Exception 0x{code:08x} ({name}) at {}",
        describe(record.ExceptionAddress as usize)
    );
    if code == 0xC000_0005 && record.NumberParameters >= 2 {
        let access = match record.ExceptionInformation[0] {
            0 => "read",
            1 => "write",
            8 => "execute",
            _ => "access",
        };
        text += &format!("; {access} of 0x{:x}", record.ExceptionInformation[1]);
    }
    eprintln!("{text}");
    eprintln!(
        "  rax={:x} rcx={:x} rdx={:x} r8={:x} r9={:x} rsp={:x}",
        context.Rax, context.Rcx, context.Rdx, context.R8, context.R9, context.Rsp
    );
    for (i, frame) in walk(*context).into_iter().enumerate() {
        eprintln!("  #{i:<2} {}", describe(frame));
    }
    CONTINUE_SEARCH
}

/// Callers of the function that calls this, nearest first: `skip` frames
/// above that caller are dropped, then up to `count` are described.
#[inline(never)]
pub(crate) fn callers(skip: usize, count: usize) -> Vec<String> {
    let mut context = CONTEXT::default();
    // SAFETY: Captures this thread's registers into a local.
    unsafe { RtlCaptureContext(&mut context) };
    // Frame 0 is this function, frame 1 the one asking.
    walk(context)
        .into_iter()
        .skip(2 + skip)
        .take(count)
        .map(describe)
        .collect()
}

/// Return addresses up the faulting thread's stack, starting at the fault.
fn walk(mut context: CONTEXT) -> Vec<usize> {
    let (mut low, mut high) = (0, 0);
    // SAFETY: Writes the current thread's stack bounds.
    unsafe { GetCurrentThreadStackLimits(&mut low, &mut high) };
    let mut frames = Vec::new();
    while frames.len() < MAX_FRAMES && context.Rip != 0 {
        frames.push(context.Rip as usize);
        let mut image_base = 0;
        // SAFETY: Lookup only reads registered and loaded unwind tables.
        let entry = unsafe { RtlLookupFunctionEntry(context.Rip, &mut image_base, None) };
        if entry.is_null() {
            // A leaf function: the return address is at rsp.
            let rsp = context.Rsp as usize;
            if rsp < low || rsp + 8 > high {
                break;
            }
            // SAFETY: rsp lies inside this thread's stack.
            context.Rip = unsafe { *(rsp as *const u64) };
            context.Rsp += 8;
        } else {
            let mut data: *mut c_void = std::ptr::null_mut();
            let mut frame = 0;
            // SAFETY: `entry` belongs to the code at Rip, found just above.
            unsafe {
                RtlVirtualUnwind(
                    UNW_FLAG_NHANDLER,
                    image_base,
                    context.Rip,
                    entry,
                    &mut context,
                    &mut data,
                    &mut frame,
                    None,
                )
            };
        }
        let rsp = context.Rsp as usize;
        if rsp < low || rsp >= high {
            break;
        }
    }
    frames
}

/// `image+0xRVA (0x... at the preferred base)` inside the game image,
/// `module.dll+0x...` inside another module, or the raw address.
pub(crate) fn describe(address: usize) -> String {
    let base = BASE.load(Ordering::SeqCst);
    let size = SIZE.load(Ordering::SeqCst);
    if let Some(rva) = address.checked_sub(base).filter(|&rva| rva < size) {
        return format!(
            "image+0x{rva:x} (0x{:x} at the preferred base)",
            PREFERRED.load(Ordering::SeqCst) + rva as u64
        );
    }
    let mut module = HMODULE::default();
    // SAFETY: FROM_ADDRESS reads `address` as an address, not a string.
    let found = unsafe {
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            windows::core::PCWSTR(address as *const u16),
            &mut module,
        )
    };
    if found.is_ok() {
        let mut path = [0u16; 260];
        // SAFETY: The buffer is writable.
        let len = unsafe { GetModuleFileNameW(Some(module), &mut path) } as usize;
        let path = String::from_utf16_lossy(&path[..len]);
        let file = path.rsplit('\\').next().unwrap_or(&path);
        return format!("{file}+0x{:x}", address - module.0 as usize);
    }
    format!("0x{address:x}")
}
