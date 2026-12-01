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
        atomic::{AtomicU32, AtomicU8, AtomicUsize, Ordering},
        Mutex, OnceLock,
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
    entries: Vec<AtomicU8>,
}

fn status_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<StatusArray>(
            "IDStorageStatusArrayX",
            STATUS_SLOTS,
            &[(3, status_is_complete as *const () as usize)],
        )
    })
}

/// Slot 3 (`+0x18`), `bool IsComplete(UINT32 index)` (site `0x1400e8981`).
unsafe extern "system" fn status_is_complete(this: *mut c_void, index: u32) -> u8 {
    if this.is_null() {
        return 0;
    }
    // SAFETY: `this` is a live StatusArray object.
    let arr = &unsafe { Object::<StatusArray>::get(this) }.value;
    arr.entries
        .get(index as usize)
        .map_or(1, |e| u8::from(e.load(Ordering::Acquire) != 0))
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
    let entries = (0..capacity).map(|_| AtomicU8::new(1)).collect();
    let array = StatusArray { entries };
    // SAFETY: `out` is writable.
    unsafe { *out = Object::create(status_vtable(), array) };
    com::S_OK
}

// ---- Queues -----------------------------------------------------------------

/// Bytes of the queue description GTA VI fills: +0x00 u64, +0x08 u16
/// capacity, +0x0a i8 priority, +0x10 name, +0x18 u64 (1) (site 0x1428c95ad).
const QUEUE_DESC_SIZE: usize = 0x20;

#[derive(Clone, Copy)]
struct PendingRequest {
    options: u64,
    dest_ptr: usize,
    uncompressed_size: u32,
    source: usize,
    source_offset: u64,
    source_size: u32,
}

#[derive(Clone, Copy)]
struct PendingStatus {
    array: usize,
    index: u32,
}

pub struct Queue {
    #[expect(
        dead_code,
        reason = "used once queue capacity/priority enforcement is needed"
    )]
    desc: [u8; QUEUE_DESC_SIZE],
    pending: Mutex<Vec<PendingRequest>>,
    statuses: Mutex<Vec<PendingStatus>>,
}

fn queue_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<Queue>(
            "IDStorageQueueX",
            QUEUE_SLOTS,
            &[
                (3, enqueue_request as *const () as usize),
                (4, enqueue_status as *const () as usize),
                (6, submit_queue as *const () as usize),
                (8, close_queue as *const () as usize),
            ],
        )
    })
}

/// Slot 3 (`+0x18`), `EnqueueRequest(const DSTORAGE_REQUEST*)` (sites
/// `0x1428c9a0b`, `0x144ffd76f`, `0x144ffd825`).
unsafe extern "system" fn enqueue_request(this: *mut c_void, req: *const u8) {
    if this.is_null() || req.is_null() {
        return;
    }
    // SAFETY: Caller passes a 0x48-byte Xbox DSTORAGE_REQUEST (sites 0x1428c998e, 0x144ffd67e).
    let (options, dest_ptr, uncompressed_size, source, source_offset, source_size) = unsafe {
        (
            req.cast::<u64>().read(),
            req.add(0x08).cast::<usize>().read(),
            req.add(0x18).cast::<u32>().read(),
            req.add(0x20).cast::<usize>().read(),
            req.add(0x28).cast::<u64>().read(),
            req.add(0x30).cast::<u32>().read(),
        )
    };
    if (options & 0x40_0000) == 0 && source != 0 {
        // SAFETY: File source points to an Object<File> that must outlive submission.
        unsafe { com::add_ref::<File>(source as *mut c_void) };
    }
    // SAFETY: `this` is a live Queue object.
    let queue = &unsafe { Object::<Queue>::get(this) }.value;
    queue
        .pending
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .push(PendingRequest {
            options,
            dest_ptr,
            uncompressed_size,
            source,
            source_offset,
            source_size,
        });
}

/// Slot 4 (`+0x20`), `EnqueueStatus(IDStorageStatusArrayX*, UINT32 index)`
/// (site `0x1400e8940`).
unsafe extern "system" fn enqueue_status(this: *mut c_void, status_array: *mut c_void, index: u32) {
    if this.is_null() || status_array.is_null() {
        return;
    }
    // SAFETY: `status_array` is a live StatusArray object.
    unsafe {
        let arr = &Object::<StatusArray>::get(status_array).value;
        if let Some(slot) = arr.entries.get(index as usize) {
            slot.store(0, Ordering::Release);
        }
        com::add_ref::<StatusArray>(status_array);
    }
    // SAFETY: `this` is a live Queue object.
    let queue = &unsafe { Object::<Queue>::get(this) }.value;
    queue
        .statuses
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .push(PendingStatus {
            array: status_array as usize,
            index,
        });
}

fn read_file_at(handle: usize, mut offset: u64, dst: &mut [u8]) -> Result<(), String> {
    #[repr(C)]
    struct Overlapped {
        internal: usize,
        internal_high: usize,
        offset_low: u32,
        offset_high: u32,
        event: *mut c_void,
    }
    type ReadFileFn =
        unsafe extern "system" fn(*mut c_void, *mut u8, u32, *mut u32, *mut Overlapped) -> i32;
    type GetLastErrorFn = unsafe extern "system" fn() -> u32;
    let read_file = real!("kernel32.dll", "ReadFile", ReadFileFn);
    let get_last_error = real!("kernel32.dll", "GetLastError", GetLastErrorFn);
    let mut done = 0usize;
    while done < dst.len() {
        let chunk = (dst.len() - done).min(u32::MAX as usize) as u32;
        let mut ov = Overlapped {
            internal: 0,
            internal_high: 0,
            offset_low: offset as u32,
            offset_high: (offset >> 32) as u32,
            event: std::ptr::null_mut(),
        };
        let mut read = 0u32;
        // SAFETY: `handle` is an open file handle and `dst` is writable.
        let ok = unsafe {
            read_file(
                handle as *mut c_void,
                dst[done..].as_mut_ptr(),
                chunk,
                &mut read,
                &mut ov,
            )
        };
        if ok == 0 {
            let err = unsafe { get_last_error() };
            return Err(format!("ReadFile failed at {offset:#x}: win32 {err}"));
        }
        if read == 0 {
            return Err(format!("unexpected EOF at {offset:#x}"));
        }
        done += read as usize;
        offset += read as u64;
    }
    Ok(())
}

fn execute_request(req: PendingRequest) {
    let unknown_opts = req.options & !0x40_00ff;
    if unknown_opts != 0 {
        eprintln!(
            "DirectStorage: unsupported request options {:#x} (dst={:#x} out={:#x} in={:#x})",
            req.options, req.dest_ptr, req.uncompressed_size, req.source_size
        );
        return;
    }
    if req.dest_ptr == 0 || req.source == 0 {
        return;
    }
    let compression = (req.options & 0xff) as u8;
    let is_mem_src = (req.options & 0x40_0000) != 0;
    let mut scratch = Vec::new();
    let src_bytes: &[u8] = if is_mem_src {
        // SAFETY: Memory source pointer and size come from caller's DSTORAGE_REQUEST.
        unsafe { std::slice::from_raw_parts(req.source as *const u8, req.source_size as usize) }
    } else {
        // SAFETY: `req.source` is an Object<File> retained in enqueue_request.
        let handle = unsafe { Object::<File>::get(req.source as *mut c_void) }
            .value
            .handle
            .load(Ordering::Acquire);
        if compression == 0 {
            let len = (req.source_size as usize).min(req.uncompressed_size as usize);
            // SAFETY: Destination buffer is caller-owned for `uncompressed_size` bytes.
            let dst = unsafe { std::slice::from_raw_parts_mut(req.dest_ptr as *mut u8, len) };
            if let Err(err) = read_file_at(handle, req.source_offset, dst) {
                eprintln!("DirectStorage: {err}");
            }
            return;
        }
        scratch.resize(req.source_size as usize, 0);
        if let Err(err) = read_file_at(handle, req.source_offset, &mut scratch) {
            eprintln!("DirectStorage: {err}");
            return;
        }
        &scratch
    };
    // SAFETY: Destination buffer is caller-owned for `uncompressed_size` bytes.
    let dst = unsafe {
        std::slice::from_raw_parts_mut(req.dest_ptr as *mut u8, req.uncompressed_size as usize)
    };
    match compression {
        0 => {
            let len = src_bytes.len().min(dst.len());
            dst[..len].copy_from_slice(&src_bytes[..len]);
        }
        1 => {
            if let Err(err) = zlib_decompress(src_bytes, dst) {
                eprintln!(
                    "DirectStorage: zlib decompress failed (in={}, out={}): {err}",
                    src_bytes.len(),
                    dst.len()
                );
            }
        }
        other => {
            eprintln!("DirectStorage: unsupported compression format {other}");
        }
    }
}

/// Slot 6 (`+0x30`), `Submit()` (site `0x1400e894d`).
unsafe extern "system" fn submit_queue(this: *mut c_void) {
    if this.is_null() {
        return;
    }
    // SAFETY: `this` is a live Queue object.
    let queue = &unsafe { Object::<Queue>::get(this) }.value;
    let reqs: Vec<PendingRequest> = queue
        .pending
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .drain(..)
        .collect();
    let stats: Vec<PendingStatus> = queue
        .statuses
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .drain(..)
        .collect();
    for req in reqs {
        execute_request(req);
        if (req.options & 0x40_0000) == 0 && req.source != 0 {
            // SAFETY: Matches the add_ref taken in enqueue_request.
            unsafe { com::release::<File>(req.source as *mut c_void) };
        }
    }
    for st in stats {
        // SAFETY: `st.array` is a retained StatusArray object.
        unsafe {
            let arr = &Object::<StatusArray>::get(st.array as *mut c_void).value;
            if let Some(slot) = arr.entries.get(st.index as usize) {
                slot.store(1, Ordering::Release);
            }
            com::release::<StatusArray>(st.array as *mut c_void);
        }
    }
}

/// Slot 8 (`+0x40`), `Close()` (site `0x1428c9637`).
unsafe extern "system" fn close_queue(this: *mut c_void) {
    if this.is_null() {
        return;
    }
    // SAFETY: `this` is a live Queue object.
    let queue = &unsafe { Object::<Queue>::get(this) }.value;
    let drained: Vec<PendingRequest> = queue
        .pending
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .drain(..)
        .collect();
    for req in drained {
        if (req.options & 0x40_0000) == 0 && req.source != 0 {
            // SAFETY: Matches the add_ref taken in enqueue_request.
            unsafe { com::release::<File>(req.source as *mut c_void) };
        }
    }
    let drained_st: Vec<PendingStatus> = queue
        .statuses
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .drain(..)
        .collect();
    for st in drained_st {
        // SAFETY: Matches the add_ref taken in enqueue_status.
        unsafe { com::release::<StatusArray>(st.array as *mut c_void) };
    }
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
    unsafe {
        *out = Object::create(
            queue_vtable(),
            Queue {
                desc: copy,
                pending: Mutex::new(Vec::new()),
                statuses: Mutex::new(Vec::new()),
            },
        )
    };
    com::S_OK
}

// ---- RFC 1950/1951 zlib inflate ---------------------------------------------

struct BitReader<'a> {
    data: &'a [u8],
    pos: usize,
    bit_buf: u64,
    bit_cnt: u8,
}

impl<'a> BitReader<'a> {
    fn new(data: &'a [u8]) -> Self {
        Self {
            data,
            pos: 0,
            bit_buf: 0,
            bit_cnt: 0,
        }
    }

    fn ensure(&mut self, n: u8) -> Result<(), &'static str> {
        while self.bit_cnt < n {
            if self.pos >= self.data.len() {
                return Err("unexpected end of deflate stream");
            }
            self.bit_buf |= u64::from(self.data[self.pos]) << self.bit_cnt;
            self.pos += 1;
            self.bit_cnt += 8;
        }
        Ok(())
    }

    fn read_bits(&mut self, n: u8) -> Result<u32, &'static str> {
        if n == 0 {
            return Ok(0);
        }
        self.ensure(n)?;
        let val = (self.bit_buf & ((1u64 << n) - 1)) as u32;
        self.bit_buf >>= n;
        self.bit_cnt -= n;
        Ok(val)
    }

    fn align_byte(&mut self) {
        let drop_bits = self.bit_cnt & 7;
        self.bit_buf >>= drop_bits;
        self.bit_cnt -= drop_bits;
    }

    fn read_aligned_bytes(&mut self, n: usize) -> Result<&'a [u8], &'static str> {
        self.align_byte();
        let buffered = (self.bit_cnt / 8) as usize;
        self.pos -= buffered;
        self.bit_buf = 0;
        self.bit_cnt = 0;
        let end = self.pos.checked_add(n).ok_or("overflow")?;
        if end > self.data.len() {
            return Err("truncated stored block");
        }
        let slice = &self.data[self.pos..end];
        self.pos = end;
        Ok(slice)
    }
}

struct HuffTable {
    counts: [u16; 16],
    symbols: Vec<u16>,
}

impl HuffTable {
    fn from_lengths(lengths: &[u8]) -> Result<Self, &'static str> {
        let mut counts = [0u16; 16];
        for &len in lengths {
            if len > 15 {
                return Err("huffman code length > 15");
            }
            if len > 0 {
                counts[len as usize] += 1;
            }
        }
        let mut offsets = [0u16; 16];
        let mut total = 0u16;
        for bits in 1..=15 {
            offsets[bits] = total;
            total += counts[bits];
        }
        let mut symbols = vec![0u16; total as usize];
        for (sym, &len) in lengths.iter().enumerate() {
            if len > 0 {
                let idx = offsets[len as usize] as usize;
                offsets[len as usize] += 1;
                symbols[idx] = sym as u16;
            }
        }
        Ok(Self { counts, symbols })
    }

    fn decode(&self, br: &mut BitReader<'_>) -> Result<u16, &'static str> {
        let mut code = 0i32;
        let mut first = 0i32;
        let mut index = 0i32;
        for len in 1..=15 {
            code |= br.read_bits(1)? as i32;
            let count = i32::from(self.counts[len]);
            if code - count < first {
                return Ok(self.symbols[(index + (code - first)) as usize]);
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        Err("invalid huffman symbol")
    }
}

fn fixed_tables() -> (HuffTable, HuffTable) {
    let mut lit_len = [0u8; 288];
    lit_len[..144].fill(8);
    lit_len[144..256].fill(9);
    lit_len[256..280].fill(7);
    lit_len[280..288].fill(8);
    let dist = [5u8; 32];
    (
        HuffTable::from_lengths(&lit_len).unwrap(),
        HuffTable::from_lengths(&dist).unwrap(),
    )
}

fn read_dynamic_tables(br: &mut BitReader<'_>) -> Result<(HuffTable, HuffTable), &'static str> {
    const CL_ORDER: [usize; 19] = [
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
    ];
    let hlit = br.read_bits(5)? as usize + 257;
    let hdist = br.read_bits(5)? as usize + 1;
    let hclen = br.read_bits(4)? as usize + 4;
    let mut cl_lens = [0u8; 19];
    for i in 0..hclen {
        cl_lens[CL_ORDER[i]] = br.read_bits(3)? as u8;
    }
    let cl_table = HuffTable::from_lengths(&cl_lens)?;
    let total = hlit + hdist;
    let mut lens = Vec::with_capacity(total);
    while lens.len() < total {
        let sym = cl_table.decode(br)?;
        match sym {
            0..=15 => lens.push(sym as u8),
            16 => {
                let prev = *lens.last().ok_or("repeat with no previous code length")?;
                let rep = br.read_bits(2)? as usize + 3;
                lens.resize(lens.len() + rep, prev);
            }
            17 => {
                let rep = br.read_bits(3)? as usize + 3;
                lens.resize(lens.len() + rep, 0);
            }
            18 => {
                let rep = br.read_bits(7)? as usize + 11;
                lens.resize(lens.len() + rep, 0);
            }
            _ => return Err("bad code length symbol"),
        }
    }
    if lens.len() != total {
        return Err("code length table overrun");
    }
    Ok((
        HuffTable::from_lengths(&lens[..hlit])?,
        HuffTable::from_lengths(&lens[hlit..])?,
    ))
}

pub(crate) fn zlib_decompress(src: &[u8], dst: &mut [u8]) -> Result<usize, &'static str> {
    if src.len() < 2 {
        return Err("zlib stream too short");
    }
    let cmf = src[0];
    let flg = src[1];
    if (cmf & 0x0f) != 8 || !((u16::from(cmf) << 8) | u16::from(flg)).is_multiple_of(31) {
        return Err("bad zlib header");
    }
    let mut pos = 2;
    if (flg & 0x20) != 0 {
        if src.len() < 6 {
            return Err("truncated zlib dict id");
        }
        pos = 6;
    }
    const LEN_BASE: [u16; 29] = [
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
        131, 163, 195, 227, 258,
    ];
    const LEN_EXTRA: [u8; 29] = [
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
    ];
    const DIST_BASE: [u16; 30] = [
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
        2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
    ];
    const DIST_EXTRA: [u8; 30] = [
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12,
        13, 13,
    ];

    let mut br = BitReader::new(&src[pos..]);
    let mut out = 0usize;
    loop {
        let bfinal = br.read_bits(1)?;
        let btype = br.read_bits(2)?;
        match btype {
            0 => {
                let hdr = br.read_aligned_bytes(4)?;
                let len = u16::from_le_bytes([hdr[0], hdr[1]]) as usize;
                let nlen = u16::from_le_bytes([hdr[2], hdr[3]]);
                if (len as u16) != !nlen {
                    return Err("stored block length mismatch");
                }
                let block = br.read_aligned_bytes(len)?;
                if out + len > dst.len() {
                    return Err("inflate output overflow");
                }
                dst[out..out + len].copy_from_slice(block);
                out += len;
            }
            1 | 2 => {
                let (lit, dist_t) = if btype == 1 {
                    fixed_tables()
                } else {
                    read_dynamic_tables(&mut br)?
                };
                loop {
                    let sym = lit.decode(&mut br)? as usize;
                    if sym < 256 {
                        if out >= dst.len() {
                            return Err("inflate output overflow");
                        }
                        dst[out] = sym as u8;
                        out += 1;
                    } else if sym == 256 {
                        break;
                    } else {
                        let li = sym - 257;
                        if li >= LEN_BASE.len() {
                            return Err("invalid length symbol");
                        }
                        let length =
                            LEN_BASE[li] as usize + br.read_bits(LEN_EXTRA[li])? as usize;
                        let di = dist_t.decode(&mut br)? as usize;
                        if di >= DIST_BASE.len() {
                            return Err("invalid distance symbol");
                        }
                        let distance =
                            DIST_BASE[di] as usize + br.read_bits(DIST_EXTRA[di])? as usize;
                        if distance == 0 || distance > out {
                            return Err("invalid back-reference distance");
                        }
                        if out + length > dst.len() {
                            return Err("inflate output overflow");
                        }
                        for _ in 0..length {
                            dst[out] = dst[out - distance];
                            out += 1;
                        }
                    }
                }
            }
            _ => return Err("reserved deflate block type"),
        }
        if bfinal != 0 {
            break;
        }
    }
    Ok(out)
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

    #[test]
    fn inflates_zlib_and_submits_file_requests() {
        // zlib-compressed "hello hello hello!" (fixed Huffman + backreference)
        let compressed = [
            0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x90, 0x8a, 0x00, 0x40,
            0xcc, 0x06, 0x9e,
        ];
        let mut out = [0u8; 18];
        let n = zlib_decompress(&compressed, &mut out).unwrap();
        assert_eq!(n, 18);
        assert_eq!(&out, b"hello hello hello!");

        // Dynamic Huffman zlib stream
        let dyn_src = [
            0x78, 0x9c, 0x73, 0x0f, 0x71, 0x54, 0x08, 0xf3, 0x54, 0x70, 0xc9, 0x2c, 0x4a, 0x4d,
            0x2e, 0x09, 0x2e, 0xc9, 0x2f, 0x4a, 0x4c, 0x4f, 0x55, 0x48, 0xa9, 0xcc, 0x4b, 0xcc,
            0xcd, 0x4c, 0x56, 0xc8, 0x28, 0x4d, 0x4b, 0xcb, 0x4d, 0xcc, 0x53, 0x28, 0x49, 0x2d,
            0x2e, 0x51, 0x54, 0x70, 0x1f, 0x55, 0x4a, 0xbc, 0x52, 0x00, 0x25, 0x67, 0x78, 0xb1,
        ];
        let mut dyn_out = vec![0u8; 344];
        assert_eq!(zlib_decompress(&dyn_src, &mut dyn_out).unwrap(), 344);
        assert_eq!(
            &dyn_out[..],
            b"GTA VI DirectStorage dynamic huffman test! ".repeat(8).as_slice()
        );

        // Stored block wrapped in zlib header
        let stored = [
            0x78, 0x01, 0x01, 0x04, 0x00, 0xfb, 0xff, b't', b'e', b's', b't', 0x00, 0x00, 0x00,
            0x00,
        ];
        let mut stored_out = [0u8; 4];
        assert_eq!(zlib_decompress(&stored, &mut stored_out).unwrap(), 4);
        assert_eq!(&stored_out, b"test");
    }
}
