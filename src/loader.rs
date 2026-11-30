//! Maps, relocates and binds x64 PE images, then enters project-built probes.

use crate::{crash, d3d12x, dstorage, graphics_abi::Clear, guard, pe, process, tls, traps, xmem};
use std::{
    cell::RefCell,
    ffi::{c_void, CString},
    fs::File,
    io::{self, Read, Seek, SeekFrom},
    ops::{Deref, DerefMut, Range},
    path::Path,
    ptr::NonNull,
};
use windows::core::{HSTRING, PCSTR};
use windows::Win32::Foundation::HMODULE;
use windows::Win32::System::{
    Diagnostics::Debug::{
        FlushInstructionCache, RtlAddFunctionTable, RtlDeleteFunctionTable,
        IMAGE_RUNTIME_FUNCTION_ENTRY,
    },
    LibraryLoader::{GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_SEARCH_SYSTEM32},
    Memory::{
        VirtualAlloc, VirtualFree, VirtualProtect, MEM_COMMIT, MEM_RELEASE, MEM_RESERVE,
        PAGE_EXECUTE_READ, PAGE_PROTECTION_FLAGS, PAGE_READONLY, PAGE_READWRITE,
    },
    Threading::GetCurrentProcess,
};

const PROBE: &str = concat!(env!("OUT_DIR"), "/xbox_compat_relocation_probe.exe");
const MARKER: &[u8; 16] = b"XC_RVA_PROBE_v1!";
const MAX_IMAGE_SIZE: usize = 256 * 1024 * 1024;
const MAX_RELOCATIONS: usize = 1_000_000;
const DIR64: u16 = 10;
const ABSOLUTE: u16 = 0;
const PROBE_LIBRARY: &str = "xbox_compat_graphics_imports.dll";
const PROBE_IMPORT: &str = "xbox_compat_clear_rgba";
type ProbeImport = unsafe extern "system" fn(*mut c_void, Clear, u32) -> u32;

const ENTRY_PROBE: &str = concat!(env!("OUT_DIR"), "/xbox_compat_entry_probe.exe");
const ENTRY_MARKER: &[u8; 16] = b"XC_ENTRY_PROBE1!";
const ENTRY_LIBRARY: &str = "xbox_compat_probe_host.dll";
const ENTRY_IMPORT: &str = "xbox_compat_probe_mix";
const ENTRY_SEED: u32 = 0x1234_5678;
const PAGE: usize = 4096;
const SCN_EXECUTE: u32 = 0x2000_0000;
const SCN_WRITE: u32 = 0x8000_0000;
/// Entry contract of `fixtures/entry_probe.rs`.
type ProbeEntry = unsafe extern "system" fn(u32) -> u32;
type ProbeMix = unsafe extern "system" fn(u32, *const u8) -> u32;

/// Committed, zero-filled pages owned by one mapped image.
struct Region {
    base: NonNull<u8>,
    len: usize,
}

impl Region {
    fn new(len: usize) -> io::Result<Self> {
        // SAFETY: Reserving and committing fresh pages has no preconditions.
        let base = unsafe { VirtualAlloc(None, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) };
        NonNull::new(base.cast())
            .map(|base| Self { base, len })
            .ok_or_else(io::Error::last_os_error)
    }

    fn protect(&self, range: Range<usize>, protection: PAGE_PROTECTION_FLAGS) -> io::Result<()> {
        assert!(range.start <= range.end && range.end <= self.len.next_multiple_of(PAGE));
        let mut old = PAGE_PROTECTION_FLAGS(0);
        // SAFETY: The range lies inside this allocation's committed pages.
        unsafe {
            VirtualProtect(
                self.base.as_ptr().add(range.start).cast(),
                range.len(),
                protection,
                &mut old,
            )
        }
        .map_err(io::Error::other)
    }
}

impl Deref for Region {
    type Target = [u8];

    fn deref(&self) -> &[u8] {
        // SAFETY: The pages are committed and initialized (zero or file data).
        unsafe { std::slice::from_raw_parts(self.base.as_ptr(), self.len) }
    }
}

impl DerefMut for Region {
    fn deref_mut(&mut self) -> &mut [u8] {
        // SAFETY: As above. Only unsealed images hand out `&mut`, and their
        // pages stay read-write until `MappedImage::seal` consumes them.
        unsafe { std::slice::from_raw_parts_mut(self.base.as_ptr(), self.len) }
    }
}

impl Drop for Region {
    fn drop(&mut self) {
        // SAFETY: The base came from VirtualAlloc and nothing references it.
        let _ = unsafe { VirtualFree(self.base.as_ptr().cast(), 0, MEM_RELEASE) };
    }
}

struct MappedImage {
    bytes: Region,
    fixups: Vec<usize>,
    // Stubs for imports nothing supplies; the image's slots point into them.
    traps: Option<traps::Stubs>,
}

/// A host function that satisfies one named import.
pub(crate) struct HostImport {
    pub(crate) library: &'static str,
    pub(crate) name: &'static str,
    pub(crate) address: usize,
}

/// An image whose pages carry their section protections. It no longer hands
/// out mutable bytes, since code and read-only data are no longer writable.
struct LoadedImage {
    tls: Option<ImageTls>,
    mapped: MappedImage,
    entry: u32,
    // Registered so the OS unwinder can walk frames in the mapped code.
    function_table: Option<NonNull<IMAGE_RUNTIME_FUNCTION_ENTRY>>,
    functions: usize,
}

/// The image's TLS directory and the carrier that holds its index.
struct ImageTls {
    layout: tls::Layout,
    carrier: tls::Carrier,
}

impl Drop for LoadedImage {
    fn drop(&mut self) {
        // Unload the carrier first: process detach may still run image
        // callbacks, which need the code mapped and the unwind table live.
        drop(self.tls.take());
        if let Some(table) = self.function_table {
            // SAFETY: The table was registered by `seal` and its pages are
            // still mapped, since `mapped` drops after this runs.
            unsafe { RtlDeleteFunctionTable(table.as_ptr()) };
        }
    }
}

impl LoadedImage {
    fn base(&self) -> u64 {
        self.mapped.base()
    }

    fn entry_address(&self) -> usize {
        self.base() as usize + self.entry as usize
    }

    /// Runs the image's TLS callbacks for process attach on this thread and
    /// forwards thread attach and detach from then on.
    ///
    /// # Safety
    /// Every import the callbacks reach must be bound to a host function with
    /// the ABI the image expects.
    unsafe fn attach_tls(&mut self) {
        let base = self.base() as usize;
        if let Some(tls) = &mut self.tls {
            // SAFETY: `prepare_tls` stored this carrier's index in the image,
            // and the caller vouches for its imports.
            unsafe { tls.carrier.attach(base, tls.layout.callbacks.clone()) };
        }
    }

    /// # Safety
    /// The image must follow the `ProbeEntry` contract and every import must
    /// be bound to a host function with the ABI the image expects.
    unsafe fn call_entry(&self, argument: u32) -> u32 {
        let address = self
            .mapped
            .bytes
            .base
            .as_ptr()
            .wrapping_add(self.entry as usize);
        // SAFETY: `seal` checked that the entry lies in an executable section,
        // and the caller guarantees the code there follows ProbeEntry.
        unsafe {
            let entry: ProbeEntry = std::mem::transmute(address);
            entry(argument)
        }
    }
}

impl MappedImage {
    fn base(&self) -> u64 {
        self.bytes.as_ptr() as u64
    }

    fn bind_probe_import(&mut self, image: &pe::Image, host: ProbeImport) -> io::Result<usize> {
        self.bind_named(image, PROBE_LIBRARY, PROBE_IMPORT, host as usize as u64)
    }

    /// Binds every import in the image, failing on any the host cannot supply.
    fn bind_all(&mut self, image: &pe::Image, hosts: &[HostImport]) -> io::Result<usize> {
        let mut bound = 0;
        for library in &image.imports {
            for symbol in &library.symbols {
                let pe::Symbol::Name(name) = symbol else {
                    return Err(invalid(format!(
                        "unresolved ordinal import from {}",
                        library.name
                    )));
                };
                let host = hosts
                    .iter()
                    .find(|host| {
                        host.library.eq_ignore_ascii_case(&library.name) && host.name == name
                    })
                    .ok_or_else(|| invalid(format!("unresolved import {}!{name}", library.name)))?;
                self.bind_named(image, &library.name, host.name, host.address as u64)?;
                bound += 1;
            }
        }
        Ok(bound)
    }

    /// Applies section protections and checks the entry point. Writable
    /// executable sections are rejected.
    fn seal(self, image: &pe::Image) -> io::Result<LoadedImage> {
        let entry = image.entry;
        let in_code = image.sections.iter().any(|section| {
            section.characteristics & SCN_EXECUTE != 0
                && entry >= section.address
                && entry < section.address + section.virtual_size
        });
        if entry == 0 || !in_code {
            return Err(invalid("entry point is outside executable section data"));
        }

        let limit = self.bytes.len.next_multiple_of(PAGE);
        self.bytes.protect(0..limit, PAGE_READONLY)?;
        for section in image.sections.iter().filter(|s| s.mapped_size() != 0) {
            let start = section.address as usize;
            if !start.is_multiple_of(PAGE) {
                return Err(invalid("section is not page-aligned"));
            }
            let flags = section.characteristics;
            let protection = match (flags & SCN_EXECUTE != 0, flags & SCN_WRITE != 0) {
                (true, true) => return Err(invalid("writable executable section")),
                (true, false) => PAGE_EXECUTE_READ,
                (false, true) => PAGE_READWRITE,
                (false, false) => PAGE_READONLY,
            };
            let end = (start + section.mapped_size() as usize)
                .next_multiple_of(PAGE)
                .min(limit);
            self.bytes.protect(start..end, protection)?;
        }
        // SAFETY: The range is this image's own allocation.
        unsafe {
            FlushInstructionCache(
                GetCurrentProcess(),
                Some(self.bytes.base.as_ptr().cast()),
                self.bytes.len,
            )
        }
        .map_err(io::Error::other)?;

        let mut loaded = LoadedImage {
            tls: None,
            mapped: self,
            entry,
            function_table: None,
            functions: 0,
        };
        if let Some((address, size)) = image.exceptions {
            let entry_size = size_of::<IMAGE_RUNTIME_FUNCTION_ENTRY>();
            let range = backed_range(image, address, size)?;
            if !(address as usize).is_multiple_of(4) || !range.len().is_multiple_of(entry_size) {
                return Err(invalid("malformed exception directory"));
            }
            let base = loaded.mapped.bytes.base.as_ptr();
            // SAFETY: The range is 4-byte aligned, file-backed and inside the
            // image, and the entries are plain integers.
            let table = unsafe {
                std::slice::from_raw_parts(
                    base.add(range.start).cast::<IMAGE_RUNTIME_FUNCTION_ENTRY>(),
                    range.len() / entry_size,
                )
            };
            // SAFETY: The table stays mapped until `LoadedImage` deletes it.
            if !unsafe { RtlAddFunctionTable(table, base as u64) } {
                return Err(invalid(
                    "RtlAddFunctionTable rejected the exception directory",
                ));
            }
            loaded.function_table = NonNull::new(table.as_ptr().cast_mut());
            loaded.functions = table.len();
        }
        Ok(loaded)
    }

    /// Returns the address-table slot for one import after checking that it
    /// still holds its unbound lookup value.
    fn unbound_slot(
        &self,
        image: &pe::Image,
        library: &pe::Library,
        index: usize,
    ) -> io::Result<(usize, u64)> {
        let slot = import_slot(image, library.address_table, index)?;
        let lookup = import_slot(image, library.lookup_table, index)?;
        let value = read_u64(&self.bytes[lookup..lookup + 8]);
        if value == 0 || read_u64(&self.bytes[slot..slot + 8]) != value {
            return Err(invalid("import slot does not match its unbound name"));
        }
        Ok((slot, value))
    }

    /// Binds each import to a host function from `hosts` if one matches,
    /// else to its export in a Windows system library. Only System32 is
    /// searched, so DLLs shipped beside the game never load. Imports neither
    /// can supply get a named trap that reports the call and ends the process.
    fn bind_imports(
        &mut self,
        image: &pe::Image,
        hosts: &[HostImport],
    ) -> io::Result<Vec<LibraryReport>> {
        let mut reports = Vec::with_capacity(image.imports.len());
        let mut trapped = Vec::new();
        for library in &image.imports {
            let module = load_system_library(&library.name);
            let mut report = LibraryReport {
                name: library.name.clone(),
                loaded: module.is_some(),
                hosted: 0,
                resolved: 0,
                missing: Vec::new(),
            };
            for (index, symbol) in library.symbols.iter().enumerate() {
                let (slot, _) = self.unbound_slot(image, library, index)?;
                let host = hosts.iter().find(|host| {
                    host.library.eq_ignore_ascii_case(&library.name)
                        && matches!(symbol, pe::Symbol::Name(name) if name == host.name)
                });
                let system = || module.and_then(|module| export(module, symbol));
                let address = match (host, host.is_none().then(system).flatten()) {
                    (Some(host), _) => {
                        report.hosted += 1;
                        host.address
                    }
                    (None, Some(address)) => {
                        report.resolved += 1;
                        address
                    }
                    (None, None) => {
                        let name = match symbol {
                            pe::Symbol::Name(name) => name.clone(),
                            pe::Symbol::Ordinal(ordinal) => format!("#{ordinal}"),
                        };
                        trapped.push((slot, format!("{}!{name}", library.name)));
                        report.missing.push(name);
                        continue;
                    }
                };
                self.bytes[slot..slot + 8].copy_from_slice(&(address as u64).to_le_bytes());
            }
            reports.push(report);
        }

        if !trapped.is_empty() {
            let (slots, names): (Vec<_>, Vec<_>) = trapped.into_iter().unzip();
            let info = traps::ImageInfo {
                base: self.base() as usize,
                size: self.bytes.len(),
                preferred_base: image.image_base,
            };
            let (stubs, addresses) = traps::build(names, &info)?;
            for (slot, address) in slots.into_iter().zip(addresses) {
                self.bytes[slot..slot + 8].copy_from_slice(&(address as u64).to_le_bytes());
            }
            self.traps = Some(stubs);
        }
        Ok(reports)
    }

    /// Loads a TLS carrier holding the image's relocated template and stores
    /// the carrier's index in the image's `_tls_index`. No image code runs.
    fn prepare_tls(&mut self, image: &pe::Image) -> io::Result<Option<ImageTls>> {
        let Some(layout) = tls::Layout::read(image, &self.bytes, self.base())? else {
            return Ok(None);
        };
        let carrier = tls::Carrier::load(&self.bytes[layout.template.clone()], layout.zero_fill)?;
        let index = layout.index;
        self.bytes[index..index + 4].copy_from_slice(&carrier.index().to_le_bytes());
        Ok(Some(ImageTls { layout, carrier }))
    }

    fn bind_named(
        &mut self,
        image: &pe::Image,
        library_name: &str,
        import_name: &str,
        address: u64,
    ) -> io::Result<usize> {
        let mut imports = image
            .imports
            .iter()
            .filter(|library| library.name.eq_ignore_ascii_case(library_name))
            .flat_map(|library| {
                library
                    .symbols
                    .iter()
                    .enumerate()
                    .map(move |(i, s)| (library, i, s))
            })
            .filter(
                |(_, _, symbol)| matches!(symbol, pe::Symbol::Name(name) if name == import_name),
            );
        let (library, index, _) = imports
            .next()
            .ok_or_else(|| invalid(format!("named import {import_name} is missing")))?;
        if imports.next().is_some() {
            return Err(invalid(format!("named import {import_name} is ambiguous")));
        }

        let (slot, value) = self.unbound_slot(image, library, index)?;
        let name_rva = u32::try_from(value)
            .ok()
            .filter(|&rva| rva != 0 && rva <= 0x7fff_ffff)
            .ok_or_else(|| invalid("import has an invalid name RVA"))?;
        let name_size = 2 + import_name.len() + 1;
        let name_offset = file_backed_offset(image, name_rva, name_size)
            .ok_or_else(|| invalid("import name is outside file-backed sections"))?;
        let name = &self.bytes[name_offset + 2..name_offset + name_size];
        if name[..import_name.len()] != *import_name.as_bytes() || name[import_name.len()] != 0 {
            return Err(invalid("import slot does not match its unbound name"));
        }

        self.bytes[slot..slot + 8].copy_from_slice(&address.to_le_bytes());
        Ok(slot)
    }
}

// Test callback for the relocation probe's graphics import. The smoke test
// only reads back its address and never enters that executable.
unsafe extern "system" fn probe_host_clear(context: *mut c_void, clear: Clear, rgba: u32) -> u32 {
    // SAFETY: This import has the same callback contract as the fixture DLL.
    unsafe { clear(context, rgba) }
}

struct LibraryReport {
    name: String,
    loaded: bool,
    hosted: usize,
    resolved: usize,
    missing: Vec<String>,
}

fn load_system_library(name: &str) -> Option<HMODULE> {
    // SAFETY: LOAD_LIBRARY_SEARCH_SYSTEM32 restricts the search to System32
    // and API-set resolution, never the game folder or working directory.
    unsafe { LoadLibraryExW(&HSTRING::from(name), None, LOAD_LIBRARY_SEARCH_SYSTEM32) }.ok()
}

fn export(module: HMODULE, symbol: &pe::Symbol) -> Option<usize> {
    let procedure = match symbol {
        pe::Symbol::Name(name) => {
            let name = CString::new(name.as_str()).ok()?;
            // SAFETY: `module` is loaded and `name` is NUL-terminated.
            unsafe { GetProcAddress(module, PCSTR(name.as_ptr().cast())) }
        }
        // SAFETY: Values below 0x10000 are read as ordinals.
        pe::Symbol::Ordinal(ordinal) => unsafe {
            GetProcAddress(module, PCSTR(usize::from(*ordinal) as *const u8))
        },
    };
    procedure.map(|procedure| procedure as usize)
}

/// Maps a game executable, relocates it, binds what System32 provides, seals
/// its pages and registers its unwind table. The entry point is not called.
pub fn dry_run(path: &Path) -> io::Result<()> {
    prepare_game(path, true)?;
    println!("Entry point and TLS callbacks not called.");
    Ok(())
}

/// Game-run launcher built from `fixtures/launcher.rs`.
pub const LAUNCHER: &str = concat!(env!("OUT_DIR"), "/xbox_compat_launcher.exe");

/// Prepares the game as `dry_run` does, then runs its TLS callbacks and
/// entry point on a thread with the stack size from its PE header. The
/// working directory becomes `directory`, so files the game writes by
/// relative path stay out of its install folder. The game owns the process
/// from then on: it normally ends it itself.
///
/// Runs only inside the launcher process (`xbox_compat_launch`), where the
/// game's TLS can take index 0.
pub fn run(path: &Path, directory: &Path) -> io::Result<u32> {
    let (image, loaded) = prepare_game(path, false)?;
    if let Some(tls) = &loaded.tls {
        if tls.carrier.index() != 0 {
            let holders: Vec<String> = tls::static_tls_modules()
                .into_iter()
                .map(|(name, index)| format!("{name}={index}"))
                .collect();
            return Err(invalid(format!(
                "the game's TLS has index {}; EXE code needs index 0. Static TLS: {}",
                tls.carrier.index(),
                holders.join(", ")
            )));
        }
        println!("TLS: game template written to the launcher's index-0 carrier");
    }
    std::fs::create_dir_all(directory)?;
    process::set_game(
        loaded.base() as usize,
        &std::path::absolute(path)?,
        &std::path::absolute(directory)?,
    );
    std::env::set_current_dir(directory)?;
    crash::install(
        loaded.base() as usize,
        image.image_size as usize,
        image.image_base,
        std::env::var_os("XBOX_COMPAT_STOP_ON_ASSERT").is_none(),
    );

    let stack = usize::try_from(image.stack_reserve)
        .unwrap_or(usize::MAX)
        .clamp(1 << 20, 1 << 30);
    println!("Working directory: {}", directory.display());
    println!("Starting game thread with a {} KiB stack", stack >> 10);
    // The image must outlive every thread the game starts, so it is never
    // unmapped while the process runs.
    let loaded = Box::leak(Box::new(loaded)) as *mut LoadedImage as usize;
    let thread = std::thread::Builder::new()
        .name("game-main".into())
        .stack_size(stack)
        .spawn(move || {
            // SAFETY: The image was leaked above, so it stays mapped. Every
            // import is bound to a host function, a Windows export or a
            // named trap that ends the process.
            unsafe {
                let loaded = &mut *(loaded as *mut LoadedImage);
                loaded.attach_tls();
                println!("TLS callbacks returned; calling entry point");
                let entry: unsafe extern "system" fn() -> u32 =
                    std::mem::transmute(loaded.entry_address());
                entry()
            }
        })?;
    let code = thread.join().map_err(|_| invalid("game thread panicked"))?;
    println!("Entry point returned {code} (0x{code:x})");
    Ok(code)
}

/// Maps, relocates, carries TLS for, binds and seals a game executable,
/// printing what it did. No game code runs.
fn prepare_game(path: &Path, list_missing: bool) -> io::Result<(pe::Image, LoadedImage)> {
    let mut file = File::open(path)?;
    let image = pe::read(&mut file)?;
    let mut mapped = map(&image, &mut file)?;
    drop(file);
    println!("File: {}", path.display());
    println!(
        "Mapped {} MiB at 0x{:x} (preferred 0x{:x}); applied {} DIR64 fixups",
        image.image_size >> 20,
        mapped.base(),
        image.image_base,
        mapped.fixups.len()
    );
    let tls = mapped.prepare_tls(&image)?;
    match &tls {
        Some(tls) => {
            let alignment = match tls.layout.alignment() {
                Some(align) if align > 16 => {
                    format!("; requests {align}-byte alignment, blocks are 16-byte aligned")
                }
                Some(align) => format!("; {align}-byte alignment"),
                None => String::new(),
            };
            println!(
                "TLS: {} byte template + {} zero fill carried at index {}; {} callbacks (not run){alignment}",
                tls.layout.template.len(),
                tls.layout.zero_fill,
                tls.carrier.index(),
                tls.layout.callbacks.len()
            );
        }
        None => println!("TLS: none"),
    }

    let mut hosts = xmem::imports();
    hosts.extend(d3d12x::imports());
    hosts.extend(process::imports());
    hosts.extend(guard::imports());
    hosts.extend(dstorage::imports());
    let reports = mapped.bind_imports(&image, &hosts)?;
    let total: usize = image.imports.iter().map(|l| l.symbols.len()).sum();
    let hosted: usize = reports.iter().map(|r| r.hosted).sum();
    let resolved: usize = reports.iter().map(|r| r.resolved).sum();
    let unresolved: Vec<_> = reports.iter().filter(|r| !r.missing.is_empty()).collect();
    println!(
        "Imports: {total} total; {hosted} host, {resolved} System32, {} unresolved across {} libraries",
        total - hosted - resolved,
        unresolved.len()
    );
    for report in reports.iter().filter(|r| r.hosted != 0) {
        println!(
            "  {} ({} of {} from host)",
            report.name,
            report.hosted,
            report.hosted + report.resolved + report.missing.len()
        );
    }
    for report in &unresolved {
        let status = if report.loaded {
            "partial"
        } else {
            "not on Windows"
        };
        println!(
            "  {} ({status}, {} of {} missing)",
            report.name,
            report.missing.len(),
            report.missing.len() + report.resolved + report.hosted
        );
        if list_missing {
            for name in &report.missing {
                println!("    {name}");
            }
        }
    }

    let mut loaded = mapped.seal(&image)?;
    loaded.tls = tls;
    println!(
        "Sealed {} sections; registered {} unwind entries; entry RVA 0x{:x}",
        image.sections.len(),
        loaded.functions,
        loaded.entry
    );
    Ok((image, loaded))
}

const TLS_PROBE: &str = concat!(env!("OUT_DIR"), "/xbox_compat_tls_probe.exe");
/// `COUNTER_START` in `fixtures/tls_probe.rs`.
const TLS_COUNTER_START: u32 = 0x1000;

struct TlsProbeReport {
    index: u32,
    callbacks: usize,
    process_attaches: u32,
    main: [u32; 3],
    main_attached: u32,
    thread_counter: u32,
    thread_attached: u32,
    thread_detaches: u32,
}

/// Maps the TLS probe, carries its TLS, runs its process-attach callback and
/// checks per-thread data and thread callbacks on this and a new thread.
fn run_tls_probe() -> io::Result<TlsProbeReport> {
    let mut file = File::open(TLS_PROBE)?;
    let image = pe::read(&mut file)?;
    let mut mapped = map(&image, &mut file)?;
    mapped.bind_all(&image, &[])?;
    let tls = mapped
        .prepare_tls(&image)?
        .ok_or_else(|| invalid("TLS probe has no TLS directory"))?;
    let (index, callbacks) = (tls.carrier.index(), tls.layout.callbacks.len());
    let mut loaded = mapped.seal(&image)?;
    loaded.tls = Some(tls);
    // SAFETY: The probe has no imports.
    unsafe { loaded.attach_tls() };

    let entry = loaded.entry_address();
    let call = move |op: u32| {
        // SAFETY: The probe follows the ProbeEntry contract and stays mapped
        // until `loaded` drops at the end of this function.
        unsafe { std::mem::transmute::<usize, ProbeEntry>(entry)(op) }
    };
    let first = [call(0), call(0)];
    let main_attached = call(1);
    let (thread_counter, thread_attached) = std::thread::spawn(move || (call(0), call(1)))
        .join()
        .map_err(|_| invalid("TLS probe thread panicked"))?;
    let report = TlsProbeReport {
        index,
        callbacks,
        process_attaches: call(2),
        main: [first[0], first[1], call(0)],
        main_attached,
        thread_counter,
        thread_attached,
        thread_detaches: call(3),
    };

    let start = TLS_COUNTER_START;
    if report.main != [start + 1, start + 2, start + 3] || report.main_attached != 0 {
        return Err(invalid(format!(
            "TLS probe main thread saw counters {:x?}, attached {}; new thread 0x{:x}, attached {}",
            report.main, report.main_attached, report.thread_counter, report.thread_attached
        )));
    }
    if report.thread_counter != start + 1 || report.thread_attached != 1 {
        return Err(invalid(format!(
            "TLS probe new thread saw counter 0x{:x}, attached {}",
            report.thread_counter, report.thread_attached
        )));
    }
    if report.process_attaches != 1 || report.thread_detaches == 0 {
        return Err(invalid(format!(
            "TLS probe saw {} process attaches and {} thread detaches",
            report.process_attaches, report.thread_detaches
        )));
    }
    Ok(report)
}

thread_local! {
    // Marker addresses the entry probe passed to the host, in call order.
    static MIX_CALLS: RefCell<Vec<usize>> = const { RefCell::new(Vec::new()) };
}

fn mix(value: u32) -> u32 {
    (value ^ 0x00c0_ffee)
        .wrapping_mul(0x9e37_79b1)
        .rotate_left(13)
}

// Bound to the entry probe's only import. It records each call on this
// thread so the host can check the probe really went through the slot.
unsafe extern "system" fn probe_host_mix(value: u32, marker: *const u8) -> u32 {
    MIX_CALLS.with_borrow_mut(|calls| calls.push(marker as usize));
    mix(value)
}

struct EntryReport {
    base: u64,
    entry: u32,
    marker: usize,
    imports: usize,
    calls: Vec<usize>,
    result: u32,
    expected: u32,
}

/// Maps the entry probe, binds its only import to `probe_host_mix`, seals the
/// pages and calls its entry point on this thread.
fn run_entry_probe(seed: u32) -> io::Result<EntryReport> {
    let mut file = File::open(ENTRY_PROBE)?;
    let image = pe::read(&mut file)?;
    if image.tls.is_some() {
        return Err(invalid(
            "TLS callbacks are not supported by the probe loader",
        ));
    }
    let mut mapped = map(&image, &mut file)?;
    let mut markers = mapped
        .bytes
        .windows(ENTRY_MARKER.len())
        .enumerate()
        .filter(|(_, window)| window == ENTRY_MARKER)
        .map(|(rva, _)| rva);
    let marker = markers
        .next()
        .ok_or_else(|| invalid("entry probe marker is missing"))?;
    if markers.next().is_some() {
        return Err(invalid("entry probe marker is ambiguous"));
    }
    let host: ProbeMix = probe_host_mix;
    let imports = mapped.bind_all(
        &image,
        &[HostImport {
            library: ENTRY_LIBRARY,
            name: ENTRY_IMPORT,
            address: host as usize,
        }],
    )?;
    let loaded = mapped.seal(&image)?;

    MIX_CALLS.take();
    // SAFETY: The fixture follows the ProbeEntry contract, and its only
    // import is bound to probe_host_mix, which has the ABI it declares.
    let result = unsafe { loaded.call_entry(seed) };
    let report = EntryReport {
        base: loaded.base(),
        entry: loaded.entry,
        marker,
        imports,
        calls: MIX_CALLS.take(),
        result,
        expected: mix(mix(seed)) ^ 0x5a5a_5a5a,
    };

    let marker_address = report.base as usize + marker;
    if report.calls.len() != 2 || report.calls.iter().any(|&a| a != marker_address) {
        return Err(invalid(format!(
            "entry probe made {} host calls; expected 2 with marker 0x{marker_address:x}",
            report.calls.len()
        )));
    }
    if report.result != report.expected {
        return Err(invalid(format!(
            "entry probe returned 0x{:08x}; expected 0x{:08x}",
            report.result, report.expected
        )));
    }
    Ok(report)
}

pub fn smoke() -> io::Result<()> {
    let mut file = File::open(PROBE)?;
    let image = pe::read(&mut file)?;
    let mut mapped = map(&image, &mut file)?;

    // Read the rebased pointer as an integer and translate it back to an RVA.
    // This verifies the target without dereferencing an address from the file.
    let (slot, target) = mapped
        .fixups
        .iter()
        .find_map(|&slot| {
            let pointer = read_u64(&mapped.bytes[slot..slot + 8]);
            let rva = usize::try_from(pointer.checked_sub(mapped.base())?).ok()?;
            let end = rva.checked_add(MARKER.len())?;
            (mapped.bytes.get(rva..end)? == MARKER).then_some((slot, rva))
        })
        .ok_or_else(|| invalid("no rebased pointer resolves to the probe marker"))?;

    // Verify that this same slot on disk points to the marker at the
    // preferred base. The disk value and rebased value must differ.
    let source = image
        .sections
        .iter()
        .find_map(|section| {
            let delta = slot.checked_sub(section.address as usize)?;
            (delta + 8 <= section.raw_size as usize)
                .then_some(u64::from(section.raw_offset) + delta as u64)
        })
        .ok_or_else(|| invalid("probe pointer has no backing bytes on disk"))?;
    let mut original = [0; 8];
    read_at(&mut file, source, &mut original)?;
    if mapped.base() == image.image_base
        || u64::from_le_bytes(original) != image.image_base + target as u64
    {
        return Err(invalid(
            "probe pointer did not change from its preferred image address",
        ));
    }

    println!(
        "Mapped x64 probe: {} sections, {} DIR64 fixups",
        image.sections.len(),
        mapped.fixups.len()
    );
    println!(
        "Preferred base: 0x{:x}; buffer base: 0x{:x}",
        image.image_base,
        mapped.base()
    );
    println!("Verified pointer at RVA 0x{slot:x} still resolves to marker at RVA 0x{target:x}");
    let host: ProbeImport = probe_host_clear;
    let slot = mapped.bind_probe_import(&image, host)?;
    if read_u64(&mapped.bytes[slot..slot + 8]) != host as usize as u64 {
        return Err(invalid(
            "mapped import slot does not contain the host address",
        ));
    }
    println!("Bound {PROBE_LIBRARY}!{PROBE_IMPORT} at import address RVA 0x{slot:x}");

    let report = run_entry_probe(ENTRY_SEED)?;
    println!(
        "Entered x64 probe at 0x{:x} + entry RVA 0x{:x}; bound {} import ({ENTRY_LIBRARY}!{ENTRY_IMPORT})",
        report.base, report.entry, report.imports
    );
    println!(
        "Probe made {} host calls with relocated marker 0x{:x} (RVA 0x{:x})",
        report.calls.len(),
        report.calls[0],
        report.marker
    );
    println!(
        "Probe returned 0x{:08x} for seed 0x{ENTRY_SEED:08x}; expected 0x{:08x}",
        report.result, report.expected
    );

    let tls = run_tls_probe()?;
    println!(
        "TLS probe: carrier index {}, {} callback, {} process attach",
        tls.index, tls.callbacks, tls.process_attaches
    );
    println!(
        "Existing thread counted 0x{:x} -> 0x{:x} -> 0x{:x}; new thread started at 0x{:x} after its attach callback",
        tls.main[0], tls.main[1], tls.main[2], tls.thread_counter
    );
    println!("Thread detach callbacks seen: {}", tls.thread_detaches);
    Ok(())
}

fn import_slot(image: &pe::Image, table: u32, index: usize) -> io::Result<usize> {
    let address = u32::try_from(index)
        .ok()
        .and_then(|index| index.checked_mul(8))
        .and_then(|offset| table.checked_add(offset))
        .filter(|address| address.is_multiple_of(8))
        .ok_or_else(|| invalid("invalid x64 import slot address"))?;
    file_backed_offset(image, address, 8)
        .ok_or_else(|| invalid("import slot is outside file-backed sections"))
}

fn file_backed_offset(image: &pe::Image, address: u32, size: usize) -> Option<usize> {
    let address = address as usize;
    let end = address.checked_add(size)?;
    image
        .sections
        .iter()
        .any(|section| {
            let start = section.address as usize;
            address >= start && end <= start + section.raw_size as usize
        })
        .then_some(address)
}

fn map(image: &pe::Image, file: &mut (impl Read + Seek)) -> io::Result<MappedImage> {
    if image.machine != 0x8664 || !image.is_pe32_plus {
        return Err(invalid("the mapper requires an x64 PE32+ image"));
    }
    let size = image.image_size as usize;
    if size > MAX_IMAGE_SIZE || image.image_base.checked_add(size as u64).is_none() {
        return Err(invalid("invalid or oversized image address range"));
    }
    let mut bytes = Region::new(size)?;
    read_at(file, 0, &mut bytes[..image.headers_size as usize])?;
    for section in &image.sections {
        if section.raw_size != 0 {
            let start = section.address as usize;
            let end = start + section.raw_size as usize;
            read_at(file, u64::from(section.raw_offset), &mut bytes[start..end])?;
        }
    }

    let mut mapped = MappedImage {
        bytes,
        fixups: Vec::new(),
        traps: None,
    };
    let delta = i128::from(mapped.base()) - i128::from(image.image_base);
    if delta != 0 {
        let (address, size) = image
            .relocations
            .ok_or_else(|| invalid("image moved but has no relocation directory"))?;
        let directory = backed_range(image, address, size)?;
        mapped.fixups = fixup_slots(image, directory, &mapped.bytes)?;
        for &slot in &mapped.fixups {
            let field = &mut mapped.bytes[slot..slot + 8];
            let adjusted = u64::try_from(i128::from(read_u64(field)) + delta)
                .map_err(|_| invalid("64-bit relocation address overflow"))?;
            field.copy_from_slice(&adjusted.to_le_bytes());
        }
    }
    Ok(mapped)
}

fn backed_range(image: &pe::Image, address: u32, size: u32) -> io::Result<Range<usize>> {
    let end = address
        .checked_add(size)
        .ok_or_else(|| invalid("relocation directory address overflow"))?;
    if size < 8
        || !address.is_multiple_of(4)
        || !image
            .sections
            .iter()
            .any(|section| address >= section.address && end <= section.address + section.raw_size)
    {
        return Err(invalid(
            "relocation directory is outside file-backed section data",
        ));
    }
    Ok(address as usize..end as usize)
}

fn fixup_slots(image: &pe::Image, directory: Range<usize>, bytes: &[u8]) -> io::Result<Vec<usize>> {
    let mut table = &bytes[directory.clone()];
    let mut fixups = Vec::new();
    while !table.is_empty() {
        let header = table
            .get(..8)
            .ok_or_else(|| invalid("truncated relocation block header"))?;
        let page = u32::from_le_bytes(header[..4].try_into().unwrap());
        let size = u32::from_le_bytes(header[4..].try_into().unwrap()) as usize;
        if !page.is_multiple_of(4096) || size < 8 || !size.is_multiple_of(4) || size > table.len() {
            return Err(invalid("invalid relocation block page or size"));
        }
        for &entry in table[8..size].as_chunks::<2>().0 {
            let entry = u16::from_le_bytes(entry);
            match entry >> 12 {
                ABSOLUTE => continue,
                DIR64 => {}
                kind => return Err(invalid(format!("unsupported x64 relocation type {kind}"))),
            }
            let slot = (u64::from(page) + u64::from(entry & 0x0fff)) as usize;
            let end = slot + 8;
            let in_section = image.sections.iter().any(|section| {
                let start = section.address as usize;
                slot >= start && end <= start + section.mapped_size() as usize
            });
            if !in_section || (slot < directory.end && end > directory.start) {
                return Err(invalid(
                    "relocation slot is outside its section or overlaps the relocation table",
                ));
            }
            if fixups.len() == MAX_RELOCATIONS {
                return Err(invalid("too many base relocations"));
            }
            fixups.push(slot);
        }
        table = &table[size..];
    }
    fixups.sort_unstable();
    if fixups.windows(2).any(|pair| pair[0] + 8 > pair[1]) {
        return Err(invalid("overlapping relocation slots"));
    }
    Ok(fixups)
}

fn read_u64(bytes: &[u8]) -> u64 {
    u64::from_le_bytes(bytes.try_into().unwrap())
}

fn read_at(file: &mut (impl Read + Seek), offset: u64, bytes: &mut [u8]) -> io::Result<()> {
    file.seek(SeekFrom::Start(offset))?;
    file.read_exact(bytes)
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    #[test]
    fn rejects_a_relocation_block_extending_past_the_directory() {
        let image = pe::read(&mut File::open(PROBE).unwrap()).unwrap();
        let mut block = [0; 12];
        block[4..8].copy_from_slice(&16u32.to_le_bytes());
        let error = fixup_slots(&image, 0..block.len(), &block).unwrap_err();
        assert_eq!(error.to_string(), "invalid relocation block page or size");
    }

    #[test]
    fn rejects_duplicate_fixups_for_the_same_field() {
        let mut file = Cursor::new(include_bytes!(concat!(
            env!("OUT_DIR"),
            "/xbox_compat_relocation_probe.exe"
        )));
        let image = pe::read(&mut file).unwrap();
        let mapped = map(&image, &mut file).unwrap();
        let slot = mapped.fixups[0] as u32;
        let mut block = [0; 12];
        block[..4].copy_from_slice(&(slot & !0x0fff).to_le_bytes());
        block[4..8].copy_from_slice(&12u32.to_le_bytes());
        let entry = (DIR64 << 12) | (slot & 0x0fff) as u16;
        block[8..10].copy_from_slice(&entry.to_le_bytes());
        block[10..12].copy_from_slice(&entry.to_le_bytes());
        let error = fixup_slots(&image, 0..block.len(), &block).unwrap_err();
        assert_eq!(error.to_string(), "overlapping relocation slots");
    }

    #[test]
    fn binds_the_named_import_once_and_rejects_a_second_write() {
        let mut file = File::open(PROBE).unwrap();
        let image = pe::read(&mut file).unwrap();
        let mut mapped = map(&image, &mut file).unwrap();
        let host: ProbeImport = probe_host_clear;
        let slot = mapped.bind_probe_import(&image, host).unwrap();
        assert_eq!(
            read_u64(&mapped.bytes[slot..slot + 8]),
            host as usize as u64
        );

        let error = mapped.bind_probe_import(&image, host).unwrap_err();
        assert_eq!(
            error.to_string(),
            "import slot does not match its unbound name"
        );
        assert_eq!(
            read_u64(&mapped.bytes[slot..slot + 8]),
            host as usize as u64
        );
    }

    #[test]
    fn enters_the_probe_and_calls_the_bound_host_function() {
        for seed in [0, ENTRY_SEED, u32::MAX] {
            let report = run_entry_probe(seed).unwrap();
            assert_eq!(report.result, mix(mix(seed)) ^ 0x5a5a_5a5a);
            assert_eq!(report.calls.len(), 2);
            assert_eq!(report.imports, 1);
        }
    }

    #[test]
    fn gives_each_thread_its_own_tls_block_and_runs_callbacks() {
        // Two probes at once: each needs its own carrier and index.
        let (a, b) = std::thread::scope(|scope| {
            let a = scope.spawn(run_tls_probe);
            let b = scope.spawn(run_tls_probe);
            (a.join().unwrap().unwrap(), b.join().unwrap().unwrap())
        });
        assert_ne!(a.index, b.index);
        assert_eq!(a.callbacks, 1);
        assert_eq!(a.thread_counter, TLS_COUNTER_START + 1);
    }

    #[test]
    fn rejects_a_template_larger_than_the_carrier_reserve() {
        let template = vec![0; 64 * 1024];
        let error = tls::Carrier::load(&template, 1).err().unwrap();
        assert!(error
            .to_string()
            .starts_with("TLS template needs 65537 bytes"));
    }

    #[test]
    fn registers_the_probe_unwind_table() {
        use windows::Win32::System::Diagnostics::Debug::RtlLookupFunctionEntry;
        let mut file = File::open(ENTRY_PROBE).unwrap();
        let image = pe::read(&mut file).unwrap();
        let mut mapped = map(&image, &mut file).unwrap();
        let host: ProbeMix = probe_host_mix;
        mapped
            .bind_all(
                &image,
                &[HostImport {
                    library: ENTRY_LIBRARY,
                    name: ENTRY_IMPORT,
                    address: host as usize,
                }],
            )
            .unwrap();
        let loaded = mapped.seal(&image).unwrap();
        assert!(loaded.functions >= 1);
        let mut base = 0;
        // SAFETY: Lookup only reads the registered table.
        let found = unsafe {
            RtlLookupFunctionEntry(loaded.base() + u64::from(loaded.entry), &mut base, None)
        };
        assert!(!found.is_null());
        assert_eq!(base, loaded.base());
    }

    #[test]
    fn binds_system_imports_and_traps_the_rest() {
        let mut file = File::open(PROBE).unwrap();
        let image = pe::read(&mut file).unwrap();
        let mut mapped = map(&image, &mut file).unwrap();
        let reports = mapped.bind_imports(&image, &[]).unwrap();
        let graphics = reports
            .iter()
            .find(|r| r.name.eq_ignore_ascii_case(PROBE_LIBRARY))
            .unwrap();
        assert!(!graphics.loaded);
        assert_eq!(graphics.missing, [PROBE_IMPORT]);
        assert!(reports
            .iter()
            .filter(|r| !r.name.eq_ignore_ascii_case(PROBE_LIBRARY))
            .all(|r| r.loaded && r.missing.is_empty() && r.resolved > 0));
        let library = image
            .imports
            .iter()
            .find(|l| l.name.eq_ignore_ascii_case(PROBE_LIBRARY))
            .unwrap();
        let slot = import_slot(&image, library.address_table, 0).unwrap();
        let trap = read_u64(&mapped.bytes[slot..slot + 8]) as usize;
        assert_eq!(
            traps::import_at(trap),
            Some(format!("{PROBE_LIBRARY}!{PROBE_IMPORT}"))
        );
    }

    #[test]
    fn refuses_to_bind_an_image_with_unresolved_imports() {
        let mut file = File::open(ENTRY_PROBE).unwrap();
        let image = pe::read(&mut file).unwrap();
        let mut mapped = map(&image, &mut file).unwrap();
        let error = mapped.bind_all(&image, &[]).unwrap_err();
        assert_eq!(
            error.to_string(),
            format!("unresolved import {ENTRY_LIBRARY}!{ENTRY_IMPORT}")
        );
    }
}
