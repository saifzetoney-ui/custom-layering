//! Host implementation of the Xbox `d3d12_xs.dll` imports.
//!
//! As with `xmem.rs`, the GDK reference is behind the Xbox developer NDA, so
//! each signature comes from GTA VI's call sites (`import-xrefs`, then
//! `dumpbin /disasm`), cited as `site 0x...` at the preferred base.

use crate::{
    com::{self, Object},
    loader::HostImport,
};
use std::{
    ffi::c_void,
    ptr,
    sync::{Mutex, MutexGuard, OnceLock},
};
use windows::Win32::Graphics::{
    Direct3D::D3D_FEATURE_LEVEL_12_0,
    Direct3D12::{
        D3D12CreateDevice, ID3D12CommandAllocator, ID3D12CommandQueue, ID3D12Device, ID3D12Fence,
        ID3D12GraphicsCommandList, ID3D12PipelineState, D3D12_COMMAND_LIST_TYPE,
        D3D12_COMMAND_QUEUE_DESC, D3D12_COMMAND_QUEUE_FLAGS, D3D12_FENCE_FLAGS,
        D3D12_HEAP_PROPERTIES, D3D12_HEAP_TYPE,
    },
};

const LIBRARY: &str = "d3d12_xs.dll";
const S_OK: i32 = 0;
/// Size of the descriptor GTA VI zeroes with one 32-byte store before the
/// call (site 0x141e1cfa9).
pub const VIRTUAL_MEMORY_DESC_SIZE: usize = 32;

static VIRTUAL_MEMORY: Mutex<Option<[u8; VIRTUAL_MEMORY_DESC_SIZE]>> = Mutex::new(None);

pub fn imports() -> Vec<HostImport> {
    vec![
        HostImport {
            library: LIBRARY,
            name: "D3D12ConfigureVirtualMemoryX",
            address: configure_virtual_memory as *const () as usize,
        },
        HostImport {
            library: LIBRARY,
            name: "D3D12XboxCreateDevice",
            address: create_device as *const () as usize,
        },
    ]
}

// ---- Device -------------------------------------------------------------------

/// Bytes of the creation parameters GTA VI zeroes and fills (site
/// 0x14247857e): +0x00 0x20004, +0x08 0x100000, +0x20/+0x24 option bytes,
/// +0x28 1, +0x3c 0x20.
const DEVICE_PARAMS_SIZE: usize = 0x50;
/// Slots in the Xbox device vtable. GTA VI calls through offsets up to
/// +0x428 (slot 133) on the device (site 0x1424745e4), so this is generous.
const DEVICE_SLOTS: usize = 192;

/// The Xbox device the game holds: a PC Direct3D 12 device underneath.
pub struct Device {
    pc: ID3D12Device,
    #[expect(dead_code, reason = "read when the creation options are decoded")]
    params: [u8; DEVICE_PARAMS_SIZE],
}

/// Device slots mapped so far. Slots 8-36 match PC `ID3D12Device`
/// numbering; later slots diverge from PC.
fn device_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<Device>(
            "ID3D12DeviceX",
            DEVICE_SLOTS,
            &[
                (0, device_query_interface as *const () as usize),
                (7, node_count as *const () as usize),
                (8, create_command_queue as *const () as usize),
                (9, create_command_allocator as *const () as usize),
                (12, create_command_list as *const () as usize),
                (13, check_feature_support as *const () as usize),
                (15, descriptor_increment as *const () as usize),
                (73, create_command_list_x as *const () as usize),
                (78, set_frame_interval as *const () as usize),
                (79, schedule_frame_event as *const () as usize),
                (26, custom_heap_properties as *const () as usize),
                (36, create_fence as *const () as usize),
                (37, device_removed_reason as *const () as usize),
                // Xbox-only slot: same description and IID as slot 8, used
                // for the compute queue (COMPUTE, DISABLE_GPU_TIMEOUT) at
                // site 0x142478813.
                (48, create_command_queue as *const () as usize),
            ],
        )
    })
}

/// # Safety
/// `this` must be a Device object.
unsafe fn device<'a>(this: *mut c_void) -> &'a Device {
    // SAFETY: The caller's contract.
    &unsafe { Object::<Device>::get(this) }.value
}

// ---- DXGI bridge ----------------------------------------------------------------

/// PC IIDs the game asks the device for (site 0x142481cd5) to reach its
/// adapter and display outputs.
const IID_IDXGI_DEVICE: [u8; 16] = [
    0xfa, 0x77, 0xec, 0x54, 0x77, 0x13, 0xe6, 0x44, 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c,
];
const IID_IDXGI_DEVICE1: [u8; 16] = [
    0x0f, 0x97, 0xdb, 0x77, 0x76, 0x62, 0x48, 0xba, 0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c,
];

/// An IDXGIDevice for the game's device. GetAdapter (slot 7) returns the
/// real PC adapter the Direct3D 12 device runs on, so everything reached
/// from it (outputs, display modes) is Windows' own DXGI.
pub struct DxgiDevice {
    adapter: windows::Win32::Graphics::Dxgi::IDXGIAdapter,
}

fn dxgi_device_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<DxgiDevice>(
            "IDXGIDevice (bridge)",
            16,
            &[(7, dxgi_get_adapter as *const () as usize)],
        )
    })
}

/// Device slot 0: answers the DXGI device IIDs with the bridge, everything
/// else as any host object does.
unsafe extern "system" fn device_query_interface(
    this: *mut c_void,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, IDXGIAdapter, IDXGIFactory4};
    // SAFETY: `iid` is 16 bytes or null.
    let requested = unsafe { com::read_iid(iid) };
    if out.is_null() || !matches!(requested, Some(IID_IDXGI_DEVICE | IID_IDXGI_DEVICE1)) {
        // SAFETY: Same contract.
        return unsafe { com::query_interface::<Device>(this, iid, out) };
    }
    // SAFETY: Called on a Device object.
    let luid = unsafe { device(this).pc.GetAdapterLuid() };
    // SAFETY: Plain DXGI factory and adapter lookups.
    let adapter = unsafe {
        CreateDXGIFactory1::<IDXGIFactory4>()
            .and_then(|f| f.EnumAdapterByLuid::<IDXGIAdapter>(luid))
    };
    match adapter {
        Ok(adapter) => {
            let iid = requested;
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    dxgi_device_vtable(),
                    "IDXGIDevice (bridge)",
                    iid,
                    DxgiDevice { adapter },
                )
            };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

/// IDXGIDevice slot 7, GetAdapter(IDXGIAdapter**). Xbox DXGI vtables
/// differ from PC past their first slots (see the output below), so the game
/// gets an adapter wrapper, not the PC object.
unsafe extern "system" fn dxgi_get_adapter(this: *mut c_void, out: *mut *mut c_void) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Called on a DxgiDevice object; `out` is writable.
    unsafe {
        let adapter = Object::<DxgiDevice>::get(this).value.adapter.clone();
        *out = Object::create(dxgi_adapter_vtable(), DxgiAdapter { pc: adapter });
    }
    com::S_OK
}

pub struct DxgiAdapter {
    pc: windows::Win32::Graphics::Dxgi::IDXGIAdapter,
}

pub struct DxgiOutput {
    pc: windows::Win32::Graphics::Dxgi::IDXGIOutput1,
}

fn dxgi_adapter_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<DxgiAdapter>(
            "IDXGIAdapterX",
            16,
            &[(7, dxgi_enum_outputs as *const () as usize)],
        )
    })
}

fn dxgi_output_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<DxgiOutput>(
            "IDXGIOutputX",
            32,
            &[(21, dxgi_display_modes as *const () as usize)],
        )
    })
}

/// Adapter slot 7, EnumOutputs(index, IDXGIOutput**) (site 0x142481d40).
unsafe extern "system" fn dxgi_enum_outputs(
    this: *mut c_void,
    index: u32,
    out: *mut *mut c_void,
) -> i32 {
    use windows::core::Interface;
    use windows::Win32::Graphics::Dxgi::IDXGIOutput1;
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Called on a DxgiAdapter object.
    let adapter = unsafe { &Object::<DxgiAdapter>::get(this).value.pc };
    // SAFETY: Plain DXGI enumeration.
    match unsafe { adapter.EnumOutputs(index) }.and_then(|output| output.cast::<IDXGIOutput1>()) {
        Ok(output) => {
            // SAFETY: `out` is writable.
            unsafe { *out = Object::create(dxgi_output_vtable(), DxgiOutput { pc: output }) };
            com::S_OK
        }
        Err(err) => {
            eprintln!("DXGI: no output {index} on the adapter: {err}");
            err.code().0
        }
    }
}

/// Output slot 21: (format, flags, UINT* count, DXGI_MODE_DESC1* modes),
/// called with a null list for the count, then with count x 32-byte
/// entries (site 0x142481d97), the shape of GetDisplayModeList1. Format 0
/// (unknown) asks for every mode, which DXGI on PC does not accept, so the
/// host answers with the desktop format's modes.
unsafe extern "system" fn dxgi_display_modes(
    this: *mut c_void,
    format: i32,
    flags: u32,
    count: *mut u32,
    modes: *mut c_void,
) -> i32 {
    use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT, DXGI_FORMAT_R8G8B8A8_UNORM};
    use windows::Win32::Graphics::Dxgi::DXGI_MODE_DESC1;
    if count.is_null() {
        return com::E_POINTER;
    }
    let format = if format == 0 {
        DXGI_FORMAT_R8G8B8A8_UNORM
    } else {
        DXGI_FORMAT(format)
    };
    // SAFETY: Called on a DxgiOutput object with the caller's buffers.
    let outcome = unsafe {
        Object::<DxgiOutput>::get(this)
            .value
            .pc
            .GetDisplayModeList1(
                format,
                windows::Win32::Graphics::Dxgi::DXGI_ENUM_MODES(flags),
                count,
                Some(modes.cast::<DXGI_MODE_DESC1>()),
            )
    };
    result(outcome)
}

/// Slot 7, GetNodeCount (site 0x142481d0b).
unsafe extern "system" fn node_count(this: *mut c_void) -> u32 {
    // SAFETY: Called on a Device object.
    unsafe { device(this).pc.GetNodeCount() }
}

/// Slot 13, CheckFeatureSupport(feature, data, size). Features the PC
/// runtime does not know (Xbox-only ones) get its usual E_INVALIDARG.
unsafe extern "system" fn check_feature_support(
    this: *mut c_void,
    feature: i32,
    data: *mut c_void,
    size: u32,
) -> i32 {
    use windows::Win32::Graphics::Direct3D12::D3D12_FEATURE;
    // SAFETY: Called on a Device object with the caller's buffer.
    let outcome = unsafe {
        device(this)
            .pc
            .CheckFeatureSupport(D3D12_FEATURE(feature), data, size)
    };
    if outcome.is_err() {
        static LOGGED: std::sync::Mutex<std::collections::BTreeSet<i32>> =
            std::sync::Mutex::new(std::collections::BTreeSet::new());
        if LOGGED
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .insert(feature)
        {
            eprintln!("D3D12: CheckFeatureSupport({feature}) not supported by the PC runtime");
        }
    }
    result(outcome)
}

/// Slot 15, GetDescriptorHandleIncrementSize(heap type).
unsafe extern "system" fn descriptor_increment(this: *mut c_void, kind: i32) -> u32 {
    use windows::Win32::Graphics::Direct3D12::D3D12_DESCRIPTOR_HEAP_TYPE;
    // SAFETY: Called on a Device object.
    unsafe {
        device(this)
            .pc
            .GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE(kind))
    }
}

/// Slot 37, GetDeviceRemovedReason.
unsafe extern "system" fn device_removed_reason(this: *mut c_void) -> i32 {
    // SAFETY: Called on a Device object.
    result(unsafe { device(this).pc.GetDeviceRemovedReason() })
}

/// Frame pacing the game asked for: interval in microseconds, period in
/// intervals, and the scheduled event offset.
pub struct FramePacing {
    pub interval_us: u32,
    pub period: u32,
    pub event_offset_us: u32,
}

static FRAME_PACING: Mutex<FramePacing> = Mutex::new(FramePacing {
    interval_us: 0,
    period: 0,
    event_offset_us: 0,
});

/// Slot 78: (output, interval, period in intervals, flags) with a null
/// output and a period of 2 or more (site 0x14247abd8), the shape of the
/// GDK's SetFrameIntervalX. Recorded for the frame-event wait.
unsafe extern "system" fn set_frame_interval(
    _this: *mut c_void,
    _output: *mut c_void,
    interval_us: u32,
    period: u32,
    _flags: u32,
) -> i32 {
    let mut pacing = lock(&FRAME_PACING);
    pacing.interval_us = interval_us;
    pacing.period = period;
    eprintln!("D3D12: frame interval {interval_us} us, period {period}");
    com::S_OK
}

/// Slot 79: (event type, offset in microseconds, flags) with type 0, the
/// frame origin (site 0x14247abfc), the shape of ScheduleFrameEventX.
unsafe extern "system" fn schedule_frame_event(
    _this: *mut c_void,
    kind: u32,
    offset_us: u32,
    _flags: u32,
) -> i32 {
    if kind == 0 {
        lock(&FRAME_PACING).event_offset_us = offset_us;
    }
    eprintln!("D3D12: frame event {kind} scheduled at +{offset_us} us");
    com::S_OK
}

/// Slot 26, GetCustomHeapProperties(nodeMask, heapType). GTA VI calls it
/// with rcx = the 20-byte result buffer and rdx = the device, the vtable
/// read through rdx (site 0x14247870d), for heap types 1, 2 and 3. The
/// buffer is returned in rax.
unsafe extern "system" fn custom_heap_properties(
    out: *mut D3D12_HEAP_PROPERTIES,
    this: *mut c_void,
    node_mask: u32,
    heap_type: i32,
) -> *mut D3D12_HEAP_PROPERTIES {
    // SAFETY: Called on a Device object.
    let pc = &unsafe { device(this) }.pc;
    // SAFETY: A plain query on a live device.
    let properties = unsafe { pc.GetCustomHeapProperties(node_mask, D3D12_HEAP_TYPE(heap_type)) };
    if !out.is_null() {
        // SAFETY: The caller's buffer holds one D3D12_HEAP_PROPERTIES.
        unsafe { *out = properties };
    }
    out
}

/// The game's command queue: a PC queue underneath.
pub struct CommandQueue {
    #[expect(dead_code, reason = "used as queue slots are mapped from call sites")]
    pc: ID3D12CommandQueue,
}

/// Slots in the Xbox command queue vtable; unknown ones are named traps.
const QUEUE_SLOTS: usize = 64;

fn queue_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| com::vtable::<CommandQueue>("ID3D12CommandQueueX", QUEUE_SLOTS, &[]))
}

/// Slot 8, CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC*, REFIID,
/// void**): rdx = a 16-byte description, r9 = the queue global (site
/// 0x14247878a).
unsafe extern "system" fn create_command_queue(
    this: *mut c_void,
    desc: *const D3D12_COMMAND_QUEUE_DESC,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if desc.is_null() || out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Called on a Device object with a valid description.
    let (pc, mut desc) = unsafe { (&device(this).pc, *desc) };
    // PC defines only DISABLE_GPU_TIMEOUT (1). GTA VI also sets 0x2 on some
    // compute queues (descriptions at 0x14615c1b0 and 0x14615c140), an
    // Xbox-only flag the PC runtime rejects.
    let xbox_only = desc.Flags.0 & !1;
    if xbox_only != 0 {
        eprintln!("D3D12: dropped Xbox queue flags 0x{xbox_only:x}");
        desc.Flags = D3D12_COMMAND_QUEUE_FLAGS(desc.Flags.0 & 1);
    }
    let desc = &desc;
    // SAFETY: Creates a queue on a live device.
    match unsafe { pc.CreateCommandQueue::<ID3D12CommandQueue>(desc) } {
        Ok(queue) => {
            eprintln!(
                "D3D12: command queue created (type {}, priority {})",
                desc.Type.0, desc.Priority
            );
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    queue_vtable(),
                    "ID3D12CommandQueueX",
                    com::read_iid(iid),
                    CommandQueue { pc: queue },
                )
            };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

/// `HRESULT D3D12XboxCreateDevice(IDXGIAdapter* adapter, const PARAMS*,
/// REFIID, void** device)`: rcx = null, rdx = parameters, r8 = IID, r9 =
/// the device global (site 0x1424785b7); a negative result is fatal. A
/// window already exists by then (CreateWindowExW at 0x14247853a).
unsafe extern "system" fn create_device(
    _adapter: *mut c_void,
    params: *const u8,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    let mut device: Option<ID3D12Device> = None;
    // SAFETY: Creates a device on the default adapter into a local.
    if let Err(err) = unsafe { D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device) } {
        eprintln!("D3D12: device creation failed: {err}");
        return err.code().0;
    }
    let Some(pc) = device else {
        return com::E_POINTER;
    };
    let mut copy = [0; DEVICE_PARAMS_SIZE];
    if !params.is_null() {
        // SAFETY: The caller's parameters are DEVICE_PARAMS_SIZE bytes.
        unsafe { ptr::copy_nonoverlapping(params, copy.as_mut_ptr(), DEVICE_PARAMS_SIZE) };
    }
    eprintln!("D3D12: device created (PC Direct3D 12, feature level 12_0)");
    // SAFETY: `out` is writable.
    unsafe {
        *out = Object::create_for(
            device_vtable(),
            "ID3D12DeviceX",
            com::read_iid(iid),
            Device { pc, params: copy },
        )
    };
    com::S_OK
}

/// `HRESULT D3D12ConfigureVirtualMemoryX(const DESC* desc)`: rcx = a
/// 32-byte descriptor, and the caller breaks into the debugger on a
/// negative result (site 0x141e1cfe0). GTA VI zeroes the descriptor and sets
/// only the dword at +4, to ceil(physical reservation / 16 GiB) + 2. That is
/// 3 when it detects a Series S and 4 otherwise. The reservation itself is
/// made next with XMemVirtualAlloc (site 0x141e1d00a).
///
/// On the console this sizes GPU virtual memory before the device exists. A
/// PC driver manages GPU virtual memory itself, so there is nothing to
/// reserve here. The host keeps the descriptor for device creation and
/// reports success.
// FILL: field names and the meaning of +4 from D3D12ConfigureVirtualMemoryX
// in the GDK's d3d12_x.h, once a GDK is available.
unsafe extern "system" fn configure_virtual_memory(desc: *const u8) -> i32 {
    if desc.is_null() {
        return com::E_INVALIDARG;
    }
    let mut copy = [0; VIRTUAL_MEMORY_DESC_SIZE];
    // SAFETY: The caller passes a descriptor of this size.
    unsafe { ptr::copy_nonoverlapping(desc, copy.as_mut_ptr(), VIRTUAL_MEMORY_DESC_SIZE) };
    *lock(&VIRTUAL_MEMORY) = Some(copy);
    S_OK
}

/// The last descriptor passed to D3D12ConfigureVirtualMemoryX.
#[cfg_attr(not(test), allow(dead_code))]
pub fn virtual_memory_desc() -> Option<[u8; VIRTUAL_MEMORY_DESC_SIZE]> {
    *lock(&VIRTUAL_MEMORY)
}

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
}

// ---- Fences ---------------------------------------------------------------------

/// The game's fence: a PC fence underneath.
pub struct Fence {
    pub pc: ID3D12Fence,
}

/// Slots in the Xbox fence vtable; unknown ones are named traps.
const FENCE_SLOTS: usize = 24;

/// Fence slots 8-10 in PC `ID3D12Fence` numbering, as the device's slots
/// have matched PC numbering so far.
fn fence_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<Fence>(
            "ID3D12FenceX",
            FENCE_SLOTS,
            &[
                (8, fence_completed_value as *const () as usize),
                (9, fence_set_event as *const () as usize),
                (10, fence_signal as *const () as usize),
            ],
        )
    })
}

/// # Safety
/// `this` must be a Fence object.
unsafe fn fence<'a>(this: *mut c_void) -> &'a ID3D12Fence {
    // SAFETY: The caller's contract.
    &unsafe { Object::<Fence>::get(this) }.value.pc
}

/// Slot 36, CreateFence(UINT64 initial, D3D12_FENCE_FLAGS, REFIID, void**):
/// GTA VI passes 0 and D3D12_FENCE_FLAG_SHARED (site 0x141d0b2fa).
unsafe extern "system" fn create_fence(
    this: *mut c_void,
    initial: u64,
    flags: i32,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Called on a Device object.
    let pc = &unsafe { device(this) }.pc;
    // SAFETY: Creates a fence on a live device.
    match unsafe { pc.CreateFence::<ID3D12Fence>(initial, D3D12_FENCE_FLAGS(flags)) } {
        Ok(fence) => {
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    fence_vtable(),
                    "ID3D12FenceX",
                    com::read_iid(iid),
                    Fence { pc: fence },
                )
            };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

unsafe extern "system" fn fence_completed_value(this: *mut c_void) -> u64 {
    // SAFETY: Called on a Fence object.
    unsafe { fence(this).GetCompletedValue() }
}

unsafe extern "system" fn fence_set_event(
    this: *mut c_void,
    value: u64,
    event: *mut c_void,
) -> i32 {
    let event = windows::Win32::Foundation::HANDLE(event);
    // SAFETY: Called on a Fence object; the event is the caller's.
    match unsafe { fence(this).SetEventOnCompletion(value, event) } {
        Ok(()) => com::S_OK,
        Err(err) => err.code().0,
    }
}

unsafe extern "system" fn fence_signal(this: *mut c_void, value: u64) -> i32 {
    // SAFETY: Called on a Fence object.
    match unsafe { fence(this).Signal(value) } {
        Ok(()) => com::S_OK,
        Err(err) => err.code().0,
    }
}

// ---- Command allocators and lists ------------------------------------------

/// Slots in Xbox command allocator and list vtables; unknown ones trap.
const ALLOCATOR_SLOTS: usize = 16;
/// GTA VI calls list slots up to +0x428 (slot 133), past PC's numbering.
const LIST_SLOTS: usize = 256;

pub struct CommandAllocator {
    pub pc: ID3D12CommandAllocator,
}

pub struct CommandList {
    pub pc: ID3D12GraphicsCommandList,
}

/// Allocator slot 8 is Reset in PC numbering.
fn allocator_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<CommandAllocator>(
            "ID3D12CommandAllocatorX",
            ALLOCATOR_SLOTS,
            &[(8, allocator_reset as *const () as usize)],
        )
    })
}

/// Command list slots 9 (Close) and 10 (Reset) in PC numbering.
fn list_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<CommandList>(
            "ID3D12GraphicsCommandListX",
            LIST_SLOTS,
            &[
                (9, list_close as *const () as usize),
                (10, list_reset as *const () as usize),
                (131, list_gpu_register as *const () as usize),
                (132, list_gpu_register as *const () as usize),
            ],
        )
    })
}

fn result(outcome: windows::core::Result<()>) -> i32 {
    outcome.map_or_else(|err| err.code().0, |()| com::S_OK)
}

/// Slot 9, CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE, REFIID, void**).
unsafe extern "system" fn create_command_allocator(
    this: *mut c_void,
    kind: i32,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Called on a Device object.
    let pc = &unsafe { device(this) }.pc;
    let kind = D3D12_COMMAND_LIST_TYPE(kind);
    // SAFETY: Creates an allocator on a live device.
    match unsafe { pc.CreateCommandAllocator::<ID3D12CommandAllocator>(kind) } {
        Ok(allocator) => {
            let value = CommandAllocator { pc: allocator };
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    allocator_vtable(),
                    "ID3D12CommandAllocatorX",
                    com::read_iid(iid),
                    value,
                )
            };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

unsafe extern "system" fn allocator_reset(this: *mut c_void) -> i32 {
    // SAFETY: Called on a CommandAllocator object.
    result(unsafe { Object::<CommandAllocator>::get(this).value.pc.Reset() })
}

/// Slot 12, CreateCommandList(nodeMask, type, allocator, initialState,
/// REFIID, void**). The allocator is one of ours. Pipeline states are not
/// mapped yet, so a non-null one is refused rather than misread.
unsafe extern "system" fn create_command_list(
    this: *mut c_void,
    node_mask: u32,
    kind: i32,
    allocator: *mut c_void,
    state: *mut c_void,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if allocator.is_null() || out.is_null() {
        return com::E_POINTER;
    }
    if !state.is_null() {
        eprintln!("D3D12: CreateCommandList with an initial pipeline state is not mapped yet");
        return com::E_INVALIDARG;
    }
    // SAFETY: Called on a Device object with one of our allocators.
    let (pc, allocator) = unsafe {
        (
            &device(this).pc,
            &Object::<CommandAllocator>::get(allocator).value.pc,
        )
    };
    // SAFETY: Creates a list on a live device.
    let list = unsafe {
        pc.CreateCommandList::<_, _, ID3D12GraphicsCommandList>(
            node_mask,
            D3D12_COMMAND_LIST_TYPE(kind),
            allocator,
            None::<&ID3D12PipelineState>,
        )
    };
    match list {
        Ok(list) => {
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    list_vtable(),
                    "ID3D12GraphicsCommandListX",
                    com::read_iid(iid),
                    CommandList { pc: list },
                )
            };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

/// Device slot 73, an Xbox command-list constructor: (const DESC*,
/// allocator, initial state, REFIID, void**) with a 16-byte description
/// `{0, 2, 1, 0}` (0x14615c190) and a DIRECT allocator (site 0x142478b71).
/// Read here as type at +0 and node mask at +8, matching that allocator.
// FILL: name the description fields from the GDK's d3d12_x.h.
unsafe extern "system" fn create_command_list_x(
    this: *mut c_void,
    desc: *const i32,
    allocator: *mut c_void,
    state: *mut c_void,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if desc.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: The description is four 32-bit fields.
    let (kind, node_mask) = unsafe { (*desc, *desc.add(2)) };
    let node_mask = if node_mask <= 1 { node_mask as u32 } else { 0 };
    // SAFETY: Same contract as CreateCommandList.
    unsafe { create_command_list(this, node_mask, kind, allocator, state, iid, out) }
}

/// List slots 131 and 132: Xbox-only calls GTA VI makes on a new list with
/// register-like operands, (0x700000, 0, 0, mask) and (0xC3C0, 0x80020000,
/// 0, mask) (sites 0x142478b9e, 0x142478bbf), before closing it. They tune
/// console GPU state that has no PC counterpart, so they are logged once
/// and ignored.
unsafe extern "system" fn list_gpu_register(_this: *mut c_void, register: u32, value: u32) {
    static LOGGED: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
    if !LOGGED.swap(true, std::sync::atomic::Ordering::Relaxed) {
        eprintln!("D3D12: ignoring Xbox GPU state writes (first: 0x{register:x} = 0x{value:x})");
    }
}

unsafe extern "system" fn list_close(this: *mut c_void) -> i32 {
    // SAFETY: Called on a CommandList object.
    result(unsafe { Object::<CommandList>::get(this).value.pc.Close() })
}

unsafe extern "system" fn list_reset(
    this: *mut c_void,
    allocator: *mut c_void,
    state: *mut c_void,
) -> i32 {
    if allocator.is_null() {
        return com::E_POINTER;
    }
    if !state.is_null() {
        eprintln!("D3D12: command list Reset with a pipeline state is not mapped yet");
        return com::E_INVALIDARG;
    }
    // SAFETY: Called on a CommandList object with one of our allocators.
    unsafe {
        let list = &Object::<CommandList>::get(this).value.pc;
        let allocator = &Object::<CommandAllocator>::get(allocator).value.pc;
        result(list.Reset(allocator, None::<&ID3D12PipelineState>))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn records_the_virtual_memory_descriptor() {
        let mut desc = [0u8; VIRTUAL_MEMORY_DESC_SIZE];
        desc[4..8].copy_from_slice(&4u32.to_le_bytes());
        // SAFETY: Host calls with the descriptor contract.
        unsafe {
            assert_eq!(configure_virtual_memory(ptr::null()), com::E_INVALIDARG);
            assert_eq!(configure_virtual_memory(desc.as_ptr()), S_OK);
        }
        assert_eq!(virtual_memory_desc(), Some(desc));
    }
}
