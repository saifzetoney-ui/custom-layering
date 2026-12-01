//! Host implementation of the Xbox `xmem.dll` imports.
//!
//! The GDK reference for xmem is behind the Xbox developer NDA and no GDK is
//! installed here, so each signature comes from GTA VI's own call sites,
//! found with `import-xrefs` and read with `dumpbin /disasm`. The evidence is
//! noted at each function as `site 0x...` (preferred-base address).
//!
//! Physical memory is emulated in 64 KiB pages, the size every GTA VI caller
//! uses. A page is a slice of a pagefile-backed section, and a physical
//! reservation is a run of 64 KiB placeholders, so mapping a page at an
//! address is `MapViewOfFile3` into its placeholder. Two addresses can map
//! the same page, as on the console.

use crate::loader::HostImport;
use std::{
    alloc::Layout,
    collections::BTreeMap,
    ffi::c_void,
    ptr,
    sync::{
        atomic::{AtomicUsize, Ordering},
        Arc, Mutex, MutexGuard,
    },
};
use windows::Win32::Foundation::{
    CloseHandle, ERROR_COMMITMENT_LIMIT, ERROR_NO_SYSTEM_RESOURCES, HANDLE, INVALID_HANDLE_VALUE,
};
use windows::Win32::System::Memory::{
    CreateFileMappingW, MapViewOfFile3, MemExtendedParameterAddressRequirements, UnmapViewOfFile2,
    VirtualAlloc, VirtualAlloc2, VirtualFree, MEMORY_MAPPED_VIEW_ADDRESS, MEM_ADDRESS_REQUIREMENTS,
    MEM_COMMIT, MEM_EXTENDED_PARAMETER, MEM_PRESERVE_PLACEHOLDER, MEM_RELEASE,
    MEM_REPLACE_PLACEHOLDER, MEM_RESERVE, MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
    PAGE_PROTECTION_FLAGS, PAGE_READONLY, PAGE_READWRITE, SEC_COMMIT, VIRTUAL_ALLOCATION_TYPE,
    VIRTUAL_FREE_TYPE,
};
use windows::Win32::System::ProcessStatus::{GetPerformanceInfo, PERFORMANCE_INFORMATION};
use windows::Win32::System::Threading::GetCurrentProcess;

const LIBRARY: &str = "xmem.dll";
const PAGE: usize = 0x1_0000;
const MEM_PHYSICAL: u32 = 0x0040_0000;
/// VirtualFree flag that splits a placeholder instead of releasing it.
const FREE_PRESERVE_PLACEHOLDER: u32 = 0x2;
/// VirtualFree flag that merges adjacent placeholders into one.
const FREE_COALESCE_PLACEHOLDERS: u32 = 0x1;
/// Allocation-type bits passed through to Windows. GTA VI also sets
/// MEM_LARGE_PAGES (0x20000000), which needs a privilege on Windows and
/// means nothing here, since pages are emulated.
const PASSED_TYPE_BITS: u32 = MEM_COMMIT.0 | MEM_RESERVE.0 | MEM_TOP_DOWN;
const MEM_TOP_DOWN: u32 = 0x0010_0000;
/// The placeholder flags have the same values on Xbox and PC. GTA VI
/// reserves with MEM_RESERVE_PLACEHOLDER, splits the range with its own
/// VirtualFree(MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) and replaces each
/// piece with MEM_REPLACE_PLACEHOLDER | MEM_PHYSICAL (sites 0x141e8649a to
/// 0x141e8666c).
const RESERVE_PLACEHOLDER: u32 = 0x0004_0000;
const REPLACE_PLACEHOLDER: u32 = 0x0000_4000;
/// Title-available memory on Xbox Series X, reported as the working-set limit.
const TITLE_MEMORY: u64 = 13_824 * 1024 * 1024;
/// GTA VI packs page numbers as 21-bit fields of `pfn >> 4` (site
/// 0x141e6c35b), so a page number must be a multiple of 16 below 2^25.
const MAX_PAGES: usize = (1 << 21) - 1;

pub fn imports() -> Vec<HostImport> {
    let xmem = |name, address: usize| HostImport {
        library: LIBRARY,
        name,
        address,
    };
    vec![
        xmem("XMemAlloc", alloc as *const () as usize),
        xmem("XMemAllocDefault", alloc as *const () as usize),
        xmem("XMemFree", free as *const () as usize),
        xmem("XMemFreeDefault", free as *const () as usize),
        xmem(
            "XMemVirtualAlloc",
            traced_virtual_alloc as *const () as usize,
        ),
        xmem(
            "XMemAllocatePhysicalPages",
            traced_allocate_physical_pages as *const () as usize,
        ),
        xmem(
            "XMemFreePhysicalPages",
            free_physical_pages as *const () as usize,
        ),
        xmem(
            "XMemMapPhysicalPages",
            traced_map_physical_pages as *const () as usize,
        ),
        xmem(
            "XMemMapPhysicalPagesScatter",
            map_physical_pages_scatter as *const () as usize,
        ),
        xmem(
            "XMemGetWorkingSetStatistics",
            working_set_statistics as *const () as usize,
        ),
        xmem(
            "XMemIsToolsMemAvailable",
            tools_memory_available as *const () as usize,
        ),
        xmem("XMemTransferMemory", transfer_memory as *const () as usize),
        // Physical reservations are runs of placeholders that the plain
        // VirtualFree cannot release in one call, so the game's VirtualFree
        // comes here first.
        HostImport {
            library: "api-ms-win-core-memory-l1-1-0.dll",
            name: "VirtualFree",
            address: virtual_free as *const () as usize,
        },
    ]
}

// ---- XMemAlloc / XMemFree -------------------------------------------------

enum Block {
    Heap(Layout),
    Virtual(usize),
}

static BLOCKS: Mutex<BTreeMap<usize, Block>> = Mutex::new(BTreeMap::new());
static ALLOCATED: AtomicUsize = AtomicUsize::new(0);

/// Alignment for an XMemAlloc attribute word. GTA VI passes 0xF0814000 for
/// pools sized in 64 KiB multiples (sites 0x141d6be29, 0x145b52570) and 0
/// otherwise. Read as bits 14-15 = page-size code (1) and bits 24-28 =
/// alignment exponent (16), that is 64 KiB pages aligned to 64 KiB.
// FILL: check dwPageSize and dwAlignment in XALLOC_ATTRIBUTES (GDK xmem.h)
// once a GDK is available; the decode above fits every value GTA VI passes.
fn alignment(attributes: u64) -> usize {
    let exponent = (attributes >> 24) & 0x1f;
    let page_size = (attributes >> 14) & 0x3;
    let mut align = if exponent == 0 { 16 } else { 1 << exponent };
    if page_size != 0 {
        align = align.max(PAGE);
    }
    align.max(16)
}

/// `PVOID XMemAlloc(SIZE_T size, ULONGLONG attributes)`: rcx = size, rdx =
/// attributes, rax = block or null (sites 0x141d6be29, 0x142474572). Memory
/// is zeroed.
unsafe extern "system" fn alloc(size: usize, attributes: u64) -> *mut c_void {
    let align = alignment(attributes);
    let (pointer, block) = if align <= 4096 {
        let Ok(layout) = Layout::from_size_align(size.max(1), align) else {
            return ptr::null_mut();
        };
        // SAFETY: The layout has a non-zero size.
        (
            unsafe { std::alloc::alloc_zeroed(layout) },
            Block::Heap(layout),
        )
    } else {
        let pointer = virtual_aligned(size, align);
        (pointer, Block::Virtual(size))
    };
    if pointer.is_null() {
        return ptr::null_mut();
    }
    ALLOCATED.fetch_add(size, Ordering::Relaxed);
    lock(&BLOCKS).insert(pointer as usize, block);
    pointer.cast()
}

/// `void XMemFree(PVOID block, ULONGLONG attributes)`: rcx = block, rdx =
/// the attributes it was allocated with (sites 0x1424745f8, 0x1443ae9a1).
/// Null and unknown pointers are ignored.
unsafe extern "system" fn free(pointer: *mut c_void, _attributes: u64) {
    let Some(block) = lock(&BLOCKS).remove(&(pointer as usize)) else {
        return;
    };
    match block {
        Block::Heap(layout) => {
            ALLOCATED.fetch_sub(layout.size(), Ordering::Relaxed);
            // SAFETY: `alloc` allocated this pointer with this layout.
            unsafe { std::alloc::dealloc(pointer.cast(), layout) };
        }
        Block::Virtual(size) => {
            ALLOCATED.fetch_sub(size, Ordering::Relaxed);
            // SAFETY: `alloc` reserved this region with VirtualAlloc2.
            let _ = unsafe { VirtualFree(pointer, 0, MEM_RELEASE) };
        }
    }
}

/// Committed read-write pages aligned to `align` (a power of two).
fn virtual_aligned(size: usize, align: usize) -> *mut u8 {
    let Some(size) = size.max(1).checked_next_multiple_of(PAGE) else {
        return ptr::null_mut();
    };
    let mut requirements = MEM_ADDRESS_REQUIREMENTS {
        Alignment: if align > PAGE { align } else { 0 },
        ..Default::default()
    };
    let mut parameter = MEM_EXTENDED_PARAMETER::default();
    parameter.Anonymous1._bitfield = MemExtendedParameterAddressRequirements.0 as u64;
    parameter.Anonymous2.Pointer = (&raw mut requirements).cast();
    let parameters = (align > PAGE).then_some(std::slice::from_mut(&mut parameter));
    // SAFETY: The parameter points at `requirements`, which outlives the call.
    unsafe {
        VirtualAlloc2(
            None,
            None,
            size,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE.0,
            parameters,
        )
    }
    .cast()
}

// ---- Physical pages -------------------------------------------------------

/// A pagefile-backed section holding one XMemAllocatePhysicalPages batch.
struct Section {
    handle: HANDLE,
    /// One physical page index for each 64 KiB slot in the section.
    slots: Mutex<Vec<usize>>,
}

// SAFETY: A section handle can be used and closed from any thread.
unsafe impl Send for Section {}
unsafe impl Sync for Section {}

impl Drop for Section {
    fn drop(&mut self) {
        // SAFETY: The handle came from CreateFileMappingW. Views that still
        // map it keep the section alive until they are unmapped.
        let _ = unsafe { CloseHandle(self.handle) };
    }
}

struct Page {
    section: Arc<Section>,
    offset: u64,
    mapped_once: bool,
}

struct Reservation {
    size: usize,
    protect: PAGE_PROTECTION_FLAGS,
    layout: Option<(usize, usize)>,
    /// Unmapped runs, start -> length, each one Windows placeholder. A run
    /// is split only when a page is mapped into it and merged again when the
    /// page is unmapped, so a reservation stays a single placeholder until
    /// pages are mapped. GTA VI reserves 16 or 24 GiB this way.
    placeholders: BTreeMap<usize, usize>,
}

impl Reservation {
    /// Makes the 64 KiB slot at `address` its own placeholder and takes it
    /// out of the unmapped runs, ready for MapViewOfFile3.
    fn carve(&mut self, address: usize) -> bool {
        let Some((&start, &len)) = self.placeholders.range(..=address).next_back() else {
            return false;
        };
        let end = start + len;
        if address >= end {
            return false;
        }
        if len != PAGE {
            let split = VIRTUAL_FREE_TYPE(MEM_RELEASE.0 | FREE_PRESERVE_PLACEHOLDER);
            // SAFETY: The slot lies inside one of our placeholders.
            if unsafe { VirtualFree(address as *mut c_void, PAGE, split) }.is_err() {
                return false;
            }
        }
        self.placeholders.remove(&start);
        if address > start {
            self.placeholders.insert(start, address - start);
        }
        if address + PAGE < end {
            self.placeholders
                .insert(address + PAGE, end - address - PAGE);
        }
        true
    }

    /// Returns the unmapped slot at `address` to the runs, merging it with
    /// the runs on either side.
    fn restore(&mut self, address: usize) {
        let left = self
            .placeholders
            .range(..address)
            .next_back()
            .filter(|&(&start, &len)| start + len == address)
            .map(|(&start, _)| start);
        let right = self.placeholders.get(&(address + PAGE)).copied();
        let start = left.unwrap_or(address);
        let end = address + PAGE + right.unwrap_or(0);
        if left.is_some() || right.is_some() {
            let merge = VIRTUAL_FREE_TYPE(MEM_RELEASE.0 | FREE_COALESCE_PLACEHOLDERS);
            // SAFETY: [start, end) is a run of adjacent placeholders of ours.
            if unsafe { VirtualFree(start as *mut c_void, end - start, merge) }.is_ok() {
                if right.is_some() {
                    self.placeholders.remove(&(address + PAGE));
                }
                self.placeholders.insert(start, end - start);
                return;
            }
        }
        self.placeholders.insert(address, PAGE);
    }
}

struct Physical {
    pages: Vec<Option<Page>>,
    unused: Vec<usize>,
    reservations: BTreeMap<usize, Reservation>,
    /// Mapped address -> page index.
    views: BTreeMap<usize, usize>,
    split_layouts: BTreeMap<usize, usize>,
    shared_allocations: BTreeMap<usize, (usize, Arc<Section>)>,
}

/// A contiguous range of mapped Xbox pages in a single Windows file mapping.
/// The handle stays valid even if the game removes its CPU views.
pub(crate) struct Backing {
    section: Arc<Section>,
    pub offset: u64,
}

impl Backing {
    pub fn handle(&self) -> HANDLE {
        self.section.handle
    }
}

pub(crate) fn mapped_backing(address: usize, size: usize) -> Option<Backing> {
    lock(&PHYSICAL).mapped_backing(address, size)
}

static PHYSICAL: Mutex<Physical> = Mutex::new(Physical {
    pages: Vec::new(),
    unused: Vec::new(),
    reservations: BTreeMap::new(),
    views: BTreeMap::new(),
    split_layouts: BTreeMap::new(),
    shared_allocations: BTreeMap::new(),
});

fn page_number(index: usize) -> u64 {
    ((index + 1) as u64) << 4
}

fn page_index(number: u64) -> Option<usize> {
    (number != 0 && number & 0xf == 0).then(|| (number >> 4) as usize - 1)
}

impl Physical {
    /// Before either zero-filled page is exposed, choose backing offsets that
    /// match the original placeholder's virtual order. PFNs and already
    /// mapped pages retain their identity, including when later aliased.
    fn order_unmapped_page(&mut self, address: usize, index: usize) {
        let Some((&base, reservation)) = self.reservations.range(..=address).next_back() else {
            return;
        };
        let Some((layout, size)) = reservation
            .layout
            .filter(|_| address - base < reservation.size)
        else {
            return;
        };
        let Some(page) = self.pages.get(index).and_then(Option::as_ref) else {
            return;
        };
        if page.mapped_once {
            return;
        }
        let section = page.section.clone();
        let mut slots = lock(&section.slots);
        if slots.len() != size / PAGE {
            return;
        }
        let desired = (address - layout) / PAGE;
        let old = page.offset as usize / PAGE;
        let Some(&other) = slots.get(desired) else {
            return;
        };
        if old == desired
            || !self
                .pages
                .get(other)
                .and_then(Option::as_ref)
                .is_some_and(|other| !other.mapped_once && Arc::ptr_eq(&section, &other.section))
        {
            return;
        }
        self.pages[index].as_mut().unwrap().offset = (desired * PAGE) as u64;
        self.pages[other].as_mut().unwrap().offset = (old * PAGE) as u64;
        slots.swap(old, desired);
    }

    fn mapped_backing(&self, address: usize, size: usize) -> Option<Backing> {
        if size == 0 || !address.is_multiple_of(PAGE) || !size.is_multiple_of(PAGE) {
            return None;
        }
        let first = address;
        let end = address.checked_add(size)?;
        if let Some((&base, (len, section))) = self.shared_allocations.range(..=address).next_back() {
            if end <= base + len {
                return Some(Backing { section: section.clone(), offset: (address - base) as u64 });
            }
        }
        let last = (end - 1) & !(PAGE - 1);
        let mut views = self.views.range(first..=last);
        let (&start, &index) = views.next()?;
        if start != first {
            return None;
        }
        let page = self.pages.get(index)?.as_ref()?;
        let mut next = start;
        for (&va, &index) in views {
            next += PAGE;
            let neighbor = self.pages.get(index)?.as_ref()?;
            if va != next
                || !Arc::ptr_eq(&page.section, &neighbor.section)
                || neighbor.offset != page.offset + (va - first) as u64
            {
                return None;
            }
        }
        (next == last).then(|| Backing {
            section: page.section.clone(),
            offset: page.offset,
        })
    }

    fn page(&self, number: u64) -> Option<usize> {
        page_index(number).filter(|&i| self.pages.get(i).is_some_and(Option::is_some))
    }

    fn reservation(&self, address: usize, size: usize) -> Option<&Reservation> {
        let (&base, reservation) = self.reservations.range(..=address).next_back()?;
        (address.checked_add(size)? <= base + reservation.size).then_some(reservation)
    }

    /// Points the 64 KiB slot at `address` at `page`, or leaves it unmapped
    /// for `None`. The view takes the reservation's CPU protection.
    fn map(&mut self, address: usize, page: Option<usize>) -> bool {
        if let Some(index) = page {
            self.order_unmapped_page(address, index);
        }
        let Physical {
            pages,
            reservations,
            views,
            ..
        } = self;
        let Some((_, reservation)) = reservations
            .range_mut(..=address)
            .next_back()
            .filter(|(&base, reservation)| address + PAGE <= base + reservation.size)
        else {
            return false;
        };
        // SAFETY: The pseudo handle needs no closing.
        let process = unsafe { GetCurrentProcess() };
        if views.remove(&address).is_some() {
            let view = MEMORY_MAPPED_VIEW_ADDRESS {
                Value: address as *mut c_void,
            };
            // SAFETY: A view of ours is mapped at `address`.
            if unsafe { UnmapViewOfFile2(process, view, MEM_PRESERVE_PLACEHOLDER) }.is_err() {
                return false;
            }
            reservation.restore(address);
        }
        let Some(index) = page else {
            return true;
        };
        let Some(page) = &pages[index] else {
            return false;
        };
        if !reservation.carve(address) {
            return false;
        }
        // SAFETY: `address` is now its own 64 KiB placeholder, and the
        // section holds the page at `offset`.
        let view = unsafe {
            MapViewOfFile3(
                page.section.handle,
                Some(process),
                Some(address as *const c_void),
                page.offset,
                PAGE,
                MEM_REPLACE_PLACEHOLDER,
                reservation.protect.0,
                None,
            )
        };
        if view.Value as usize != address {
            reservation.restore(address);
            return false;
        }
        pages[index].as_mut().unwrap().mapped_once = true;
        views.insert(address, index);
        true
    }

    /// Unmaps every page in the reservation at `base` and releases its
    /// placeholders. False if `base` is not a reservation of ours.
    fn release(&mut self, base: usize) -> bool {
        let Some(size) = self.reservations.get(&base).map(|r| r.size) else {
            return false;
        };
        let mapped: Vec<usize> = self
            .views
            .range(base..base + size)
            .map(|(&va, _)| va)
            .collect();
        for va in mapped {
            self.map(va, None);
        }
        let reservation = self.reservations.remove(&base).unwrap();
        for &start in reservation.placeholders.keys() {
            // SAFETY: Each run is a placeholder of ours with no view.
            let _ = unsafe { VirtualFree(start as *mut c_void, 0, MEM_RELEASE) };
        }
        true
    }
}

/// CPU protection for an Xbox protect value. The low byte is the Windows
/// PAGE_* value. Higher bits (0x800, 0x2000, 0x20000 in GTA VI) select GPU
/// behavior and are dropped. Views only take no-access, read-only or
/// read-write, since sections are created read-write.
fn cpu_protect(xbox: u32) -> PAGE_PROTECTION_FLAGS {
    match xbox & 0xff {
        0x01 => PAGE_NOACCESS,
        0x02 | 0x20 => PAGE_READONLY,
        _ => PAGE_READWRITE,
    }
}

/// `PVOID XMemVirtualAlloc(PVOID address, SIZE_T size, DWORD type,
/// ULONGLONG attributes, DWORD protect)`: five arguments, the fifth on the
/// stack (sites 0x141e6c1cb, 0x14193e220, 0x141d6e64f). Types seen are
/// 0x20003000, 0x20402000 and 0x20403000. MEM_RESERVE with MEM_PHYSICAL
/// and no MEM_COMMIT reserves addresses for XMemMapPhysicalPages.
unsafe extern "system" fn virtual_alloc(
    address: *mut c_void,
    size: usize,
    allocation_type: u32,
    _attributes: u64,
    protect: u32,
) -> *mut c_void {
    // The title allocates this GPU-visible CPU pool at startup with
    // 0x2404. Its buffers must share the same bytes with Direct3D.
    if address.is_null()
        && allocation_type & !0x2000_0000 == (MEM_RESERVE | MEM_COMMIT).0
        && protect == 0x2404
    {
        return allocate_shared_pool(size);
    }
    let protect = cpu_protect(protect);
    if allocation_type & MEM_PHYSICAL != 0 && allocation_type & MEM_COMMIT.0 == 0 {
        if allocation_type & REPLACE_PLACEHOLDER != 0 {
            return adopt_placeholder(address, size, protect);
        }
        return reserve_physical(address, size, protect);
    }
    if allocation_type & RESERVE_PLACEHOLDER != 0 {
        let requested = (!address.is_null()).then_some(address.cast_const());
        // SAFETY: Reserving a placeholder has no preconditions.
        let base = unsafe {
            VirtualAlloc2(
                None,
                requested,
                size,
                MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                PAGE_NOACCESS.0,
                None,
            )
        };
        if !base.is_null() {
            lock(&PHYSICAL).split_layouts.insert(base as usize, size);
        }
        return base;
    }
    let passed = VIRTUAL_ALLOCATION_TYPE(allocation_type & PASSED_TYPE_BITS);
    // SAFETY: Same contract as VirtualAlloc.
    let result = unsafe { VirtualAlloc(Some(address.cast_const()), size, passed, protect) };
    if result.is_null() {
        use windows::Win32::Foundation::{GetLastError, SetLastError};
        // Capture GetLastError before collecting diagnostic context.
        let code = unsafe { GetLastError() };
        let error = std::io::Error::from_raw_os_error(code.0 as i32);
        eprintln!("xmem: Windows VirtualAlloc failed for {size} bytes: {error}");
        unsafe { SetLastError(code) };
    }
    result
}

pub(crate) fn allocate_shared_pool(size: usize) -> *mut c_void {
    let Some(size) = size.checked_next_multiple_of(PAGE).filter(|&size| size != 0) else {
        return ptr::null_mut();
    };
    // SAFETY: An anonymous pagefile-backed section has no preconditions.
    let Ok(handle) = (unsafe {
        CreateFileMappingW(
            INVALID_HANDLE_VALUE, None, PAGE_READWRITE | SEC_COMMIT,
            (size as u64 >> 32) as u32, size as u32, None,
        )
    }) else {
        return ptr::null_mut();
    };
    let section = Arc::new(Section { handle, slots: Mutex::new(Vec::new()) });
    // SAFETY: The section is live and at least size bytes long.
    let view = unsafe {
        MapViewOfFile3(handle, Some(GetCurrentProcess()), None, 0, size, VIRTUAL_ALLOCATION_TYPE(0), PAGE_READWRITE.0, None)
    };
    if !view.Value.is_null() {
        lock(&PHYSICAL).shared_allocations.insert(view.Value as usize, (size, section));
    }
    view.Value
}

fn host_commit_headroom() -> Option<usize> {
    let mut perf = PERFORMANCE_INFORMATION::default();
    // SAFETY: The output is writable for the supplied structure size.
    unsafe { GetPerformanceInfo(&mut perf, size_of::<PERFORMANCE_INFORMATION>() as u32) }.ok()?;
    Some(perf.CommitLimit.saturating_sub(perf.CommitTotal) * perf.PageSize)
}

fn create_physical_page_section(bytes: usize) -> windows::core::Result<HANDLE> {
    let create = || {
        // SAFETY: An anonymous pagefile-backed section has no preconditions.
        unsafe {
            CreateFileMappingW(
                INVALID_HANDLE_VALUE, None, PAGE_READWRITE | SEC_COMMIT,
                (bytes as u64 >> 32) as u32, bytes as u32, None,
            )
        }
    };
    let mut result = create();
    for delay_ms in [100, 200, 400] {
        let Err(ref error) = result else { break };
        if error.code() != ERROR_COMMITMENT_LIMIT.to_hresult()
            && error.code() != ERROR_NO_SYSTEM_RESOURCES.to_hresult()
        {
            break;
        }
        // No physical-page or mapping locks are held while waiting.
        std::thread::sleep(std::time::Duration::from_millis(delay_ms));
        result = create();
    }
    result
}

/// Turns an existing placeholder the game split off itself into a physical
/// reservation. It must be exactly one placeholder of `size` bytes.
fn adopt_placeholder(
    address: *mut c_void,
    size: usize,
    protect: PAGE_PROTECTION_FLAGS,
) -> *mut c_void {
    use windows::Win32::System::Memory::{
        VirtualQuery, MEMORY_BASIC_INFORMATION, MEM_RESERVE as RESERVED,
    };
    let mut info = MEMORY_BASIC_INFORMATION::default();
    // SAFETY: Queries an address into a local struct.
    let written = unsafe {
        VirtualQuery(
            Some(address.cast_const()),
            &mut info,
            size_of::<MEMORY_BASIC_INFORMATION>(),
        )
    };
    let exact = written != 0
        && info.BaseAddress == address
        && info.RegionSize == size
        && info.State == RESERVED
        && (address as usize).is_multiple_of(PAGE)
        && size.is_multiple_of(PAGE);
    if !exact {
        return ptr::null_mut();
    }
    let mut physical = lock(&PHYSICAL);
    let base = address as usize;
    let layout = physical
        .split_layouts
        .range(..=base)
        .next_back()
        .filter(|&(&start, &total)| base - start <= total && size <= total - (base - start))
        .map(|(&start, &total)| (start, total));
    let reservation = Reservation {
        size,
        protect,
        layout,
        placeholders: BTreeMap::from([(address as usize, size)]),
    };
    physical.reservations.insert(base, reservation);
    if let Some((start, total)) = layout {
        if physical
            .reservations
            .range(start..start + total)
            .filter(|(_, reservation)| reservation.layout == layout)
            .map(|(_, reservation)| reservation.size)
            .sum::<usize>()
            == total
        {
            physical.split_layouts.remove(&start);
        }
    }
    address
}

/// Reserves one placeholder covering `size` bytes. Slots are split off it
/// as pages are mapped.
fn reserve_physical(
    address: *mut c_void,
    size: usize,
    protect: PAGE_PROTECTION_FLAGS,
) -> *mut c_void {
    let Some(size) = size.max(1).checked_next_multiple_of(PAGE) else {
        return ptr::null_mut();
    };
    if !(address as usize).is_multiple_of(PAGE) {
        return ptr::null_mut();
    }
    let requested = (!address.is_null()).then_some(address.cast_const());
    // SAFETY: Reserving a placeholder has no preconditions.
    let base = unsafe {
        VirtualAlloc2(
            None,
            requested,
            size,
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
            PAGE_NOACCESS.0,
            None,
        )
    };
    if !base.is_null() {
        let reservation = Reservation {
            size,
            protect,
            layout: None,
            placeholders: BTreeMap::from([(base as usize, size)]),
        };
        lock(&PHYSICAL)
            .reservations
            .insert(base as usize, reservation);
    }
    base
}

/// `BOOL VirtualFree(PVOID, SIZE_T, DWORD)` from api-ms-win-core-memory.
/// Releasing a physical reservation unmaps its pages and frees its
/// placeholders. Everything else goes to Windows.
pub(crate) unsafe extern "system" fn virtual_free(address: *mut c_void, size: usize, free_type: u32) -> i32 {
    if free_type == MEM_RELEASE.0 && size == 0 {
        let mut physical = lock(&PHYSICAL);
        let base = address as usize;
        if physical.shared_allocations.contains_key(&base) {
            // SAFETY: This address is the base of a view owned by the map.
            if unsafe { UnmapViewOfFile2(GetCurrentProcess(), MEMORY_MAPPED_VIEW_ADDRESS { Value: address }, Default::default()) }.is_err() {
                return 0;
            }
            physical.shared_allocations.remove(&base);
            return 1;
        }
        if physical.release(base) {
            return 1;
        }
        // Keep the lock across release and bookkeeping. Windows can reuse
        // this address immediately, and a new reservation may record a layout.
        // SAFETY: Same contract as VirtualFree.
        let result = unsafe { VirtualFree(address, 0, MEM_RELEASE) };
        if result.is_ok() {
            physical.split_layouts.remove(&base);
        }
        return i32::from(result.is_ok());
    }
    // SAFETY: Same contract as VirtualFree. On failure Windows has set the
    // thread's last error for the caller.
    i32::from(unsafe { VirtualFree(address, size, VIRTUAL_FREE_TYPE(free_type)) }.is_ok())
}

/// `BOOL XMemAllocatePhysicalPages(ULONGLONG attributes, PULONG_PTR count,
/// PULONG_PTR pages)`: ecx = attributes (0x380, 0x280), rdx = in/out page
/// count, r8 = array of count u64 page numbers; eax nonzero on success, and
/// the caller checks the count came back unchanged (sites 0x141e6c22d,
/// 0x141e866e4). Pages are 64 KiB and zero-filled.
unsafe extern "system" fn allocate_physical_pages(
    _attributes: u64,
    count: *mut usize,
    pages: *mut u64,
) -> i32 {
    if count.is_null() || pages.is_null() {
        return 0;
    }
    // SAFETY: The caller passes a valid count.
    let wanted = unsafe { *count };
    if wanted == 0 {
        return 1;
    }
    let Some(bytes) = wanted.checked_mul(PAGE) else {
        return 0;
    };
    let fail = || {
        // SAFETY: As above.
        unsafe { *count = 0 };
        0
    };
    let handle = match create_physical_page_section(bytes) {
        Ok(handle) => handle,
        Err(error) => {
            if let Some(available) = host_commit_headroom() {
                eprintln!("xmem: CreateFileMappingW failed for {bytes} bytes (commit headroom {available} bytes): {error}");
            } else {
                eprintln!("xmem: CreateFileMappingW failed for {bytes} bytes: {error}");
            }
            return fail();
        }
    };
    let section = Arc::new(Section {
        handle,
        slots: Mutex::new(Vec::new()),
    });
    let mut physical = lock(&PHYSICAL);
    let mut slots = lock(&section.slots);
    if physical.pages.len() - physical.unused.len() + wanted > MAX_PAGES {
        eprintln!("xmem: physical page table cannot allocate {wanted} pages");
        return fail();
    }
    slots.reserve_exact(wanted);
    for i in 0..wanted {
        let page = Page {
            section: section.clone(),
            offset: (i * PAGE) as u64,
            mapped_once: false,
        };
        let index = match physical.unused.pop() {
            Some(index) => {
                physical.pages[index] = Some(page);
                index
            }
            None => {
                physical.pages.push(Some(page));
                physical.pages.len() - 1
            }
        };
        slots.push(index);
        // SAFETY: The caller's array holds `wanted` entries.
        unsafe { *pages.add(i) = page_number(index) };
    }
    1
}

/// `BOOL XMemFreePhysicalPages(ULONG_PTR count, PULONG_PTR pages)`: rcx =
/// count, rdx = page array (sites 0x141e6c32d, 0x141e868e2). Pages still
/// mapped are unmapped first.
unsafe extern "system" fn free_physical_pages(count: usize, pages: *const u64) -> i32 {
    if pages.is_null() {
        return 0;
    }
    let mut physical = lock(&PHYSICAL);
    let mut ok = 1;
    for i in 0..count {
        // SAFETY: The caller's array holds `count` entries.
        let Some(index) = physical.page(unsafe { *pages.add(i) }) else {
            ok = 0;
            continue;
        };
        let mapped: Vec<usize> = physical
            .views
            .iter()
            .filter(|&(_, &page)| page == index)
            .map(|(&va, _)| va)
            .collect();
        for va in mapped {
            physical.map(va, None);
        }
        physical.pages[index] = None;
        physical.unused.push(index);
    }
    ok
}

/// `PVOID XMemMapPhysicalPages(PVOID address, ULONG_PTR count, PULONG_PTR
/// pages)`: rcx = address in a physical reservation, rdx = count, r8 =
/// page array; rax is checked for null (sites 0x141e6c295, 0x141e86738).
/// A null array or a zero entry unmaps.
unsafe extern "system" fn map_physical_pages(
    address: *mut c_void,
    count: usize,
    pages: *const u64,
) -> *mut c_void {
    let base = address as usize;
    let mut physical = lock(&PHYSICAL);
    let fits = count
        .checked_mul(PAGE)
        .filter(|_| base.is_multiple_of(PAGE))
        .and_then(|size| physical.reservation(base, size))
        .is_some();
    if !fits {
        return ptr::null_mut();
    }
    for i in 0..count {
        // SAFETY: A non-null array holds `count` entries.
        let number = if pages.is_null() {
            0
        } else {
            unsafe { *pages.add(i) }
        };
        let page = match number {
            0 => None,
            number => match physical.page(number) {
                Some(index) => Some(index),
                None => return ptr::null_mut(),
            },
        };
        if !physical.map(base + i * PAGE, page) {
            return ptr::null_mut();
        }
    }
    address
}

/// `BOOL XMemMapPhysicalPagesScatter(PVOID* addresses, ULONG_PTR count,
/// PULONG_PTR pages)`: rcx = address array, edx = count, r8 = page array
/// or null to unmap all; eax nonzero on success (sites 0x140b18dde,
/// 0x140f2cc3e). A zero page entry unmaps that address.
unsafe extern "system" fn map_physical_pages_scatter(
    addresses: *const *mut c_void,
    count: usize,
    pages: *const u64,
) -> i32 {
    if addresses.is_null() {
        return 0;
    }
    let mut physical = lock(&PHYSICAL);
    for i in 0..count {
        // SAFETY: The caller's arrays hold `count` entries.
        let (address, number) = unsafe {
            (
                *addresses.add(i) as usize,
                if pages.is_null() { 0 } else { *pages.add(i) },
            )
        };
        if !address.is_multiple_of(PAGE) || physical.reservation(address, PAGE).is_none() {
            return 0;
        }
        let page = match number {
            0 => None,
            number => match physical.page(number) {
                Some(index) => Some(index),
                None => return 0,
            },
        };
        if !physical.map(address, page) {
            return 0;
        }
    }
    1
}

// ---- Statistics and tools memory -----------------------------------------

const STATISTICS_SIZE: usize = 0x78;

/// `BOOL XMemGetWorkingSetStatistics(DWORD kind, STATS* stats)`: ecx =
/// kind (0x2000000A, 0x20000001), rdx = a 0x78-byte buffer the caller zeroes
/// first; eax nonzero on success (sites 0x142216008, 0x14247454e). The
/// caller reads `+0x00 - +0x08` as free bytes, so +0x00 is reported as the
/// title memory limit and +0x08 as bytes allocated through xmem. Other
/// fields stay zero.
// FILL: name the remaining fields (+0x10/+0x18 u64 and +0x48/+0x4c u32 are
// read in the tools path at 0x14221604c) from the GDK's xmem.h.
unsafe extern "system" fn working_set_statistics(_kind: u32, stats: *mut u8) -> i32 {
    if stats.is_null() {
        return 0;
    }
    let physical = {
        let physical = lock(&PHYSICAL);
        (physical.pages.len() - physical.unused.len()) * PAGE
    };
    let used = (ALLOCATED.load(Ordering::Relaxed) + physical) as u64;
    // SAFETY: The caller's buffer is 0x78 bytes.
    unsafe {
        ptr::write_bytes(stats, 0, STATISTICS_SIZE);
        stats.cast::<u64>().write_unaligned(TITLE_MEMORY);
        stats.add(8).cast::<u64>().write_unaligned(used);
    }
    1
}

/// `BOOL XMemIsToolsMemAvailable(void)` (site 0x142215fd7). Retail
/// consoles have no tools memory, and GTA VI only calls this from a debug
/// path that breaks into the debugger when it returns false.
unsafe extern "system" fn tools_memory_available() -> i32 {
    0
}

/// `BOOL XMemTransferMemory(DWORD direction, SIZE_T bytes)`: ecx = 1, rdx
/// = bytes rounded to 2 MiB (site 0x14221608e). There is no tools memory
/// to move, as above.
unsafe extern "system" fn transfer_memory(_direction: u32, _bytes: usize) -> i32 {
    0
}

// ---- Tracing --------------------------------------------------------------------

/// XBOX_COMPAT_TRACE_XMEM prints each reservation, physical allocation and
/// mapping with its result.
fn tracing() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("XBOX_COMPAT_TRACE_XMEM").is_some())
}

unsafe extern "system" fn traced_virtual_alloc(
    address: *mut c_void,
    size: usize,
    allocation_type: u32,
    attributes: u64,
    protect: u32,
) -> *mut c_void {
    // SAFETY: Same contract.
    let result = unsafe { virtual_alloc(address, size, allocation_type, attributes, protect) };
    if tracing() || result.is_null() {
        eprintln!(
            "xmem: XMemVirtualAlloc(0x{size:x} bytes, type 0x{allocation_type:x}, attributes 0x{attributes:x}, protect 0x{protect:x}) -> {result:p}"
        );
    }
    result
}

unsafe extern "system" fn traced_allocate_physical_pages(
    attributes: u64,
    count: *mut usize,
    pages: *mut u64,
) -> i32 {
    // SAFETY: Reading the caller's count before the call.
    let wanted = if count.is_null() {
        0
    } else {
        unsafe { *count }
    };
    // SAFETY: Same contract.
    let result = unsafe { allocate_physical_pages(attributes, count, pages) };
    if tracing() || result == 0 {
        eprintln!("xmem: XMemAllocatePhysicalPages({wanted} pages, attributes 0x{attributes:x}) -> {result}");
    }
    result
}

unsafe extern "system" fn traced_map_physical_pages(
    address: *mut c_void,
    count: usize,
    pages: *const u64,
) -> *mut c_void {
    // SAFETY: Same contract.
    let result = unsafe { map_physical_pages(address, count, pages) };
    if tracing() || result.is_null() {
        eprintln!("xmem: XMemMapPhysicalPages({address:p}, {count} pages) -> {result:p}");
    }
    result
}

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
}

#[cfg(test)]
mod tests {
    use super::*;

    const RESERVE_PHYSICAL: u32 = 0x2040_2000;

    #[test]
    fn allocates_aligned_zeroed_blocks_and_frees_them() {
        // SAFETY: Host calls with the xmem contract.
        unsafe {
            let pool = alloc(0x60000, 0xF081_4000);
            assert!(!pool.is_null());
            assert!((pool as usize).is_multiple_of(PAGE));
            let small = alloc(0x80, 0);
            assert!(!small.is_null() && (small as usize).is_multiple_of(16));
            assert!(std::slice::from_raw_parts(small.cast::<u8>(), 0x80)
                .iter()
                .all(|&b| b == 0));
            free(pool, 0xF081_4000);
            free(small, 0);
            free(ptr::null_mut(), 0);
        }
        assert_eq!(alignment(0x1F00_0000), 1 << 31);
    }

    #[test]
    fn maps_aliases_and_unmaps_physical_pages() {
        // SAFETY: Host calls with the xmem contract on memory they return.
        unsafe {
            let region = virtual_alloc(ptr::null_mut(), 4 * PAGE, RESERVE_PHYSICAL, 3, 4);
            assert!(!region.is_null());
            let mut count = 2usize;
            let mut pages = [0u64; 2];
            assert_eq!(
                allocate_physical_pages(0x380, &mut count, pages.as_mut_ptr()),
                1
            );
            assert_eq!(count, 2);
            assert!(pages.iter().all(|&p| p != 0 && p % 16 == 0 && p < 1 << 25));

            // Map both pages at slots 0-1, then page 0 again at slot 3.
            assert_eq!(map_physical_pages(region, 2, pages.as_ptr()), region);
            let slot = |i: usize| region.byte_add(i * PAGE);
            assert_eq!(map_physical_pages(slot(3), 1, pages.as_ptr()), slot(3));
            let backing = mapped_backing(region as usize, 2 * PAGE)
                .expect("consecutive pages share a backing section");
            assert_eq!(backing.offset, 0);
            assert!(mapped_backing(slot(1) as usize, 2 * PAGE).is_none());
            slot(0).cast::<u32>().write(0xfeed);
            slot(1).cast::<u32>().write(0xbeef);
            assert_eq!(slot(3).cast::<u32>().read(), 0xfeed, "alias sees the page");

            // Scatter page 1 into slot 2 and unmap slot 3.
            let addresses = [slot(2), slot(3)];
            let scatter = [pages[1], 0];
            assert_eq!(
                map_physical_pages_scatter(addresses.as_ptr(), 2, scatter.as_ptr()),
                1
            );
            assert_eq!(slot(2).cast::<u32>().read(), 0xbeef);
            assert!(mapped_backing(slot(1) as usize, 2 * PAGE).is_none());
            assert!(!lock(&PHYSICAL).views.contains_key(&(slot(3) as usize)));

            // A range running past the reservation and unknown pages are
            // refused. (The address right after it may belong to another
            // test's reservation, so a straddling range is what's checked.)
            assert!(map_physical_pages(slot(3), 2, pages.as_ptr()).is_null());
            let bogus = [0x10u64 << 21];
            assert!(map_physical_pages(slot(3), 1, bogus.as_ptr()).is_null());

            assert_eq!(free_physical_pages(2, pages.as_ptr()), 1);
            assert_eq!(virtual_free(region, 0, MEM_RELEASE.0), 1);
            assert!(!lock(&PHYSICAL)
                .reservations
                .contains_key(&(region as usize)));
        }
    }

    /// Size of the Windows region that starts at `address`.
    fn region_size(address: usize) -> usize {
        use windows::Win32::System::Memory::{VirtualQuery, MEMORY_BASIC_INFORMATION};
        let mut info = MEMORY_BASIC_INFORMATION::default();
        // SAFETY: Querying an address of ours into a local struct.
        let written = unsafe {
            VirtualQuery(
                Some(address as *const c_void),
                &mut info,
                size_of::<MEMORY_BASIC_INFORMATION>(),
            )
        };
        assert_ne!(written, 0);
        assert_eq!(info.BaseAddress as usize, address);
        info.RegionSize
    }

    #[test]
    fn splits_placeholders_on_map_and_merges_them_on_unmap() {
        // SAFETY: Host calls with the xmem contract on memory they return.
        unsafe {
            let region = virtual_alloc(ptr::null_mut(), 4 * PAGE, RESERVE_PHYSICAL, 0x21, 4);
            let base = region as usize;
            assert_eq!(region_size(base), 4 * PAGE, "one placeholder before use");

            let mut count = 1usize;
            let mut page = [0u64; 1];
            assert_eq!(
                allocate_physical_pages(0x380, &mut count, page.as_mut_ptr()),
                1
            );
            let slot = region.byte_add(2 * PAGE);
            assert_eq!(map_physical_pages(slot, 1, page.as_ptr()), slot);
            let runs = lock(&PHYSICAL).reservations[&base].placeholders.clone();
            assert_eq!(
                runs,
                BTreeMap::from([(base, 2 * PAGE), (base + 3 * PAGE, PAGE)])
            );
            assert_eq!(region_size(base), 2 * PAGE);
            assert_eq!(region_size(base + 2 * PAGE), PAGE);
            slot.cast::<u64>().write(42);

            assert_eq!(map_physical_pages(slot, 1, ptr::null()), slot);
            let runs = lock(&PHYSICAL).reservations[&base].placeholders.clone();
            assert_eq!(runs, BTreeMap::from([(base, 4 * PAGE)]));
            assert_eq!(region_size(base), 4 * PAGE, "merged back into one");

            assert_eq!(free_physical_pages(1, page.as_ptr()), 1);
            assert_eq!(virtual_free(region, 0, MEM_RELEASE.0), 1);
        }
    }

    #[test]
    fn split_reservation_keeps_first_mapped_pages_in_virtual_order() {
        // SAFETY: The addresses and PFNs used below are returned by these calls.
        unsafe {
            let base = virtual_alloc(ptr::null_mut(), 2 * PAGE, RESERVE_PLACEHOLDER, 7, 1);
            assert!(!base.is_null());
            let high = base.byte_add(PAGE);
            assert_eq!(
                virtual_free(base, PAGE, MEM_RELEASE.0 | FREE_PRESERVE_PLACEHOLDER),
                1
            );
            let replace = RESERVE_PHYSICAL | REPLACE_PLACEHOLDER;
            assert_eq!(virtual_alloc(base, PAGE, replace, 7, 4), base);
            assert_eq!(virtual_alloc(high, PAGE, replace, 7, 4), high);

            let mut count = 2;
            let mut pages = [0; 2];
            assert_eq!(
                allocate_physical_pages(0, &mut count, pages.as_mut_ptr()),
                1
            );
            assert_eq!(map_physical_pages(high, 1, &pages[0]), high);
            high.cast::<u32>().write(0xfedc);
            assert_eq!(map_physical_pages(base, 1, &pages[1]), base);
            let backing = mapped_backing(base as usize, 2 * PAGE).unwrap();
            assert_eq!(backing.offset, 0);
            assert_eq!(high.cast::<u32>().read(), 0xfedc);
            assert_eq!(base.cast::<u32>().read(), 0);

            // The first page keeps its bytes even if a later alias changes VA.
            assert_eq!(map_physical_pages(base, 1, &pages[0]), base);
            assert_eq!(base.cast::<u32>().read(), 0xfedc);
            assert!(mapped_backing(base as usize, 2 * PAGE).is_none());
            assert_eq!(free_physical_pages(count, pages.as_ptr()), 1);
            assert_eq!(virtual_free(base, 0, MEM_RELEASE.0), 1);
            assert_eq!(virtual_free(high, 0, MEM_RELEASE.0), 1);
        }
    }

    #[test]
    fn reserves_24_gib_as_one_placeholder() {
        const SIZE: usize = 24 << 30;
        // SAFETY: Host calls with the xmem contract on memory they return.
        unsafe {
            let region = virtual_alloc(ptr::null_mut(), SIZE, RESERVE_PHYSICAL, 0x21, 4);
            assert!(!region.is_null());
            assert_eq!(region_size(region as usize), SIZE);
            let mut count = 1usize;
            let mut page = [0u64; 1];
            assert_eq!(
                allocate_physical_pages(0x380, &mut count, page.as_mut_ptr()),
                1
            );
            let last = region.byte_add(SIZE - PAGE);
            assert_eq!(map_physical_pages(last, 1, page.as_ptr()), last);
            last.cast::<u32>().write(7);
            assert_eq!(free_physical_pages(1, page.as_ptr()), 1);
            assert_eq!(
                region_size(region as usize),
                SIZE,
                "freeing unmapped and merged"
            );
            assert_eq!(virtual_free(region, 0, MEM_RELEASE.0), 1);
        }
    }

    #[test]
    fn plain_virtual_alloc_and_free_reach_windows() {
        // SAFETY: Host calls with the VirtualAlloc contract.
        unsafe {
            let block = virtual_alloc(ptr::null_mut(), 0x20000, 0x2000_3000, 0x183, 0x22004);
            assert!(!block.is_null());
            block.cast::<u64>().write(7);
            assert_eq!(virtual_free(block, 0, MEM_RELEASE.0), 1);
        }
    }

    #[test]
    fn reports_working_set_and_no_tools_memory() {
        let mut stats = [0xffu8; STATISTICS_SIZE];
        // SAFETY: The buffer is 0x78 bytes.
        unsafe {
            assert_eq!(working_set_statistics(0x2000_0001, stats.as_mut_ptr()), 1);
            assert_eq!(tools_memory_available(), 0);
            assert_eq!(transfer_memory(1, 0x20_0000), 0);
        }
        let limit = u64::from_le_bytes(stats[..8].try_into().unwrap());
        let used = u64::from_le_bytes(stats[8..16].try_into().unwrap());
        assert_eq!(limit, TITLE_MEMORY);
        assert!(used < limit);
        assert!(stats[16..].iter().all(|&b| b == 0));
    }
}
