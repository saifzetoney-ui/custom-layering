//! Host implementation of the Xbox `d3d12_xs.dll` imports.
//!
//! As with `xmem.rs`, the GDK reference is behind the Xbox developer NDA, so
//! each signature comes from GTA VI's call sites (`import-xrefs`, then
//! `dumpbin /disasm`), cited as `site 0x...` at the preferred base.

use crate::{
    com::{self, Object},
    loader::HostImport,
    xmem,
};
use std::{
    cell::UnsafeCell,
    ffi::c_void,
    ptr,
    sync::{Arc, Mutex, MutexGuard, OnceLock},
};
use windows::core::{Interface, GUID};
use windows::Win32::Foundation::RECT;
use windows::Win32::Graphics::Direct3D::D3D_PRIMITIVE_TOPOLOGY;
use windows::Win32::Graphics::Direct3D12::{
    D3D12GetDebugInterface, ID3D12CommandSignature, ID3D12Debug, ID3D12Device2, ID3D12Device3,
    ID3D12Device4, ID3D12Device5, ID3D12Heap, ID3D12InfoQueue, ID3D12QueryHeap, ID3D12Resource,
    ID3D12RootSignature, D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS, D3D12_CLEAR_VALUE,
    D3D12_COMMAND_SIGNATURE_DESC, D3D12_COMPARISON_FUNC, D3D12_FILTER,
    D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, D3D12_MESSAGE, D3D12_PIPELINE_STATE_STREAM_DESC,
    D3D12_QUERY_HEAP_DESC, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO,
    D3D12_RESOURCE_ALLOCATION_INFO1, D3D12_RESOURCE_DESC, D3D12_RESOURCE_DIMENSION_BUFFER,
    D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER, D3D12_RESOURCE_STATE_COMMON, D3D12_SAMPLER_DESC,
    D3D12_TEXTURE_ADDRESS_MODE, ID3D12GraphicsCommandList5, D3D12_INDEX_BUFFER_VIEW, D3D12_SHADING_RATE,
    D3D12_SHADING_RATE_1X1, D3D12_SHADING_RATE_COMBINER, D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
    D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT, D3D12_VIEWPORT,
    D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE,
};
use windows::Win32::Graphics::{
    Direct3D::{ID3DBlob, D3D_FEATURE_LEVEL_12_0},
    Direct3D12::{
        D3D12CreateDevice, D3D12SerializeVersionedRootSignature, ID3D12CommandAllocator,
        ID3D12CommandQueue, ID3D12DescriptorHeap, ID3D12Device, ID3D12Fence,
        ID3D12GraphicsCommandList, ID3D12PipelineState, D3D12_COMMAND_LIST_TYPE,
        D3D12_COMMAND_QUEUE_DESC, D3D12_COMMAND_QUEUE_FLAGS,
        D3D12_COMPUTE_PIPELINE_STATE_DESC, D3D12_CONSTANT_BUFFER_VIEW_DESC,
        D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DEPTH_STENCIL_VIEW_DESC, D3D12_DESCRIPTOR_HEAP_DESC,
        D3D12_DESCRIPTOR_HEAP_TYPE, D3D12_FENCE_FLAGS, D3D12_HEAP_FLAGS, D3D12_HEAP_PROPERTIES,
        D3D12_HEAP_TYPE, D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RENDER_TARGET_VIEW_DESC, D3D12_RESOURCE_ALLOCATION_INFO, D3D12_RESOURCE_STATES,
        D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_READ,
        D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_DEST,
        D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_SHADER_RESOURCE_VIEW_DESC, D3D12_SRV_DIMENSION_BUFFER, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_UNORDERED_ACCESS_VIEW_DESC, D3D12_VERSIONED_ROOT_SIGNATURE_DESC,
    },
};

const LIBRARY: &str = "d3d12_xs.dll";
const BVH_LIBRARY: &str = "XboxBvhBuilder.dll";
const XG_LIBRARY: &str = "xg_xs.dll";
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
        HostImport {
            library: LIBRARY,
            name: "D3D12SerializeVersionedRootSignature",
            address: serialize_versioned_root_signature as *const () as usize,
        },
        HostImport {
            library: BVH_LIBRARY,
            name: "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z",
            address: bvh_ctor as *const () as usize,
        },
        HostImport {
            library: BVH_LIBRARY,
            name: "??1XboxBvhBuilder@@QEAA@XZ",
            address: bvh_dtor as *const () as usize,
        },
        HostImport {
            library: BVH_LIBRARY,
            name: "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z",
            address: bvh_set_64bit_morton as *const () as usize,
        },
        HostImport {
            library: BVH_LIBRARY,
            name: "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z",
            address: bvh_prebuild_info as *const () as usize,
        },
        HostImport {
            library: XG_LIBRARY,
            name: "XGSuggestSwizzleMode",
            address: xg_suggest_swizzle_mode as *const () as usize,
        },
        HostImport {
            library: XG_LIBRARY,
            name: "XGCreateTextureComputer",
            address: xg_create_texture_computer as *const () as usize,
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

struct GpuVaMapping {
    xbox_va: u64,
    size: u64,
    gpu_va: u64,
    resource: ID3D12Resource,
}

impl GpuVaMapping {
    fn translate(&self, address: u64, bytes: u64) -> Option<u64> {
        let offset = address.checked_sub(self.xbox_va)?;
        (bytes <= self.size.checked_sub(offset)?).then(|| self.gpu_va + offset)
    }

    fn contains_native(&self, address: u64, bytes: u64) -> bool {
        address.checked_sub(self.gpu_va)
            .and_then(|offset| self.size.checked_sub(offset))
            .is_some_and(|remaining| bytes <= remaining)
    }
}

/// The Xbox device the game holds: a PC Direct3D 12 device underneath.
pub struct Device {
    pc: ID3D12Device,
    #[expect(dead_code, reason = "read when the creation options are decoded")]
    params: [u8; DEVICE_PARAMS_SIZE],
    va_mappings: Arc<Mutex<Vec<GpuVaMapping>>>,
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
                (14, create_descriptor_heap as *const () as usize),
                (15, descriptor_increment as *const () as usize),
                (16, create_root_signature as *const () as usize),
                (17, create_constant_buffer_view as *const () as usize),
                (18, create_shader_resource_view as *const () as usize),
                (19, create_unordered_access_view as *const () as usize),
                (20, create_render_target_view as *const () as usize),
                (21, create_depth_stencil_view as *const () as usize),
                (24, copy_descriptors_simple as *const () as usize),
                (73, create_command_list_x as *const () as usize),
                (74, register_virtual_memory_x as *const () as usize),
                (78, set_frame_interval as *const () as usize),
                (79, schedule_frame_event as *const () as usize),
                (80, wait_frame_event as *const () as usize),
                (25, resource_allocation_info as *const () as usize),
                (26, custom_heap_properties as *const () as usize),
                (27, create_committed_resource as *const () as usize),
                (36, create_fence as *const () as usize),
                (37, device_removed_reason as *const () as usize),
                (39, create_query_heap as *const () as usize),
                (41, create_command_signature as *const () as usize),
                // Xbox-only slot: same description and IID as slot 8, used
                // for the compute queue (COMPUTE, DISABLE_GPU_TIMEOUT) at
                // site 0x142478813.
                (48, create_command_queue as *const () as usize),
                (57, load_graphics_cache as *const () as usize),
                (61, create_sampler_x as *const () as usize),
                (62, create_compute_pipeline_state_x as *const () as usize),
                (67, load_cached_pipeline_state as *const () as usize),
                (70, create_shader_resource_view_x as *const () as usize),
                (86, create_pipeline_state as *const () as usize),
                (108, resource_allocation_info1 as *const () as usize),
                (127, create_committed_resource_x as *const () as usize),
                (133, create_buffer_at_address as *const () as usize),
            ],
        )
    })
}

fn check_health(pc: &ID3D12Device, site: &str) {
    static TRIPPED: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
    if TRIPPED.load(std::sync::atomic::Ordering::Relaxed) {
        return;
    }
    // SAFETY: `pc` is a live ID3D12Device.
    if let Err(err) = unsafe { pc.GetDeviceRemovedReason() } {
        if !TRIPPED.swap(true, std::sync::atomic::Ordering::Relaxed) {
            eprintln!("D3D12: FIRST device removal observed at {site}: {err}");
        }
    }
}

/// # Safety
/// `this` must be a Device object.
unsafe fn device<'a>(this: *mut c_void) -> &'a Device {
    // SAFETY: The caller's contract.
    &unsafe { Object::<Device>::get(this) }.value
}

/// Slot 133 (sites `0x141e8684c` for buffers, `0x14193e2d4` for placed
/// resources/textures): `address`, `D3D12_RESOURCE_DESC`, `initial_layout`
/// (from `0x144dbffb0`), optional `D3D12_CLEAR_VALUE`, REFIID, and output slot.
unsafe extern "system" fn create_buffer_at_address(
    this: *mut c_void,
    address: u64,
    desc: *const D3D12_RESOURCE_DESC,
    initial_state: u32,
    clear: *const D3D12_CLEAR_VALUE,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: The caller provides a writable COM output parameter.
    unsafe { out.write(ptr::null_mut()) };
    if desc.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Both inputs are readable for their ABI-defined sizes.
    let (mut desc_val, req_iid) = unsafe { (desc.read(), iid.read()) };
    if req_iid != ID3D12Resource::IID {
        return com::E_NOINTERFACE;
    }
    if desc_val.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER {
        let heap = D3D12_HEAP_PROPERTIES {
            Type: D3D12_HEAP_TYPE_DEFAULT,
            ..Default::default()
        };
        let state = barrier_layout_to_state(initial_state);
        // SAFETY: Forwards texture creation at `address` onto a default PC heap.
        return unsafe { committed_resource(this, &heap, 0, desc, state, clear, iid, out) };
    }
    if desc_val.Width == 0
        || !matches!(initial_state, 0 | u32::MAX)
        || !clear.is_null()
        || desc_val.Flags.0 & !0x20004 != 0
    {
        eprintln!(
            "D3D12: slot 133 unsupported description {desc_val:?}, state {initial_state:#x}"
        );
        return com::E_INVALIDARG;
    }
    // 0x20000 is present in the Xbox descriptor template at 0x14615c340.
    // Preserve ALLOW_UNORDERED_ACCESS. This buffer starts in PC COMMON.
    desc_val.Flags.0 &= !0x20000;
    // SAFETY: The call is on one of our live Xbox device objects.
    let dev = unsafe { device(this) };
    let pc = &dev.pc;
    if !address.is_multiple_of(0x10000) {
        return create_buffer_slice(dev, address, desc_val, out);
    }
    match placed_buffer(pc, address, &desc_val) {
        Ok(resource) => {
            // SAFETY: `resource` is a live buffer; GetGPUVirtualAddress is valid.
            let gpu_va = unsafe { resource.GetGPUVirtualAddress() };
            let out_ptr = resource.clone().into_raw();
            lock(&dev.va_mappings).push(GpuVaMapping {
                xbox_va: address,
                size: desc_val.Width,
                gpu_va,
                resource,
            });
            // SAFETY: Transfer one COM reference to the writable output.
            unsafe { out.write(out_ptr) };
            eprintln!(
                "D3D12: slot 133 created a placed buffer at Xbox VA {address:#x} ({} bytes)",
                desc_val.Width
            );
            com::S_OK
        }
        Err(err) => {
            eprintln!(
                "D3D12: slot 133 at Xbox VA {address:#x} ({desc_val:?}, initial {initial_state:#x}): {err}"
            );
            err.code().0
        }
    }
}

struct BufferSlice {
    parent: ID3D12Resource,
    desc: D3D12_RESOURCE_DESC,
    xbox_va: u64,
    offset: u64,
    gpu_va: u64,
}

fn buffer_slice_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| com::vtable::<BufferSlice>("ID3D12ResourceX buffer slice", 15, &[
        (8, slice_map as *const () as usize),
        (9, slice_unmap as *const () as usize),
        (10, slice_desc as *const () as usize),
        (11, slice_gpu_address as *const () as usize),
    ]))
}

unsafe fn buffer_slice<'a>(resource: *mut c_void) -> Option<&'a BufferSlice> {
    // SAFETY: The caller passes a live native or layer COM pointer, or null.
    if resource.is_null() || unsafe { resource.cast::<*const usize>().read() } != buffer_slice_vtable().as_ptr() {
        return None;
    }
    // SAFETY: The vtable identifies this allocation as a BufferSlice.
    Some(&unsafe { Object::<BufferSlice>::get(resource) }.value)
}

unsafe extern "system" fn slice_map(
    this: *mut c_void, subresource: u32,
    _read_range: *const windows::Win32::Graphics::Direct3D12::D3D12_RANGE,
    out: *mut *mut c_void,
) -> i32 {
    // SAFETY: The vtable is reached only on a live BufferSlice.
    let slice = &unsafe { Object::<BufferSlice>::get(this) }.value;
    if subresource != 0 || !is_readable_cpu_range(slice.xbox_va, slice.desc.Width as usize) {
        return com::E_INVALIDARG;
    }
    if !out.is_null() {
        // SAFETY: Caller provided the optional writable output pointer.
        unsafe { out.write(slice.xbox_va as *mut c_void) };
    }
    com::S_OK
}

unsafe extern "system" fn slice_unmap(
    _this: *mut c_void, _subresource: u32,
    _written: *const windows::Win32::Graphics::Direct3D12::D3D12_RANGE,
) {
    // The guest already owns a persistent CPU mapping for the shared heap.
}

unsafe extern "system" fn slice_desc(this: *mut c_void, out: *mut D3D12_RESOURCE_DESC) {
    // SAFETY: This is a live slice and the host ABI supplies a writable slot.
    unsafe { out.write(Object::<BufferSlice>::get(this).value.desc) };
}

unsafe extern "system" fn slice_gpu_address(this: *mut c_void) -> u64 {
    // SAFETY: The vtable is reached only on a live BufferSlice.
    unsafe { Object::<BufferSlice>::get(this) }.value.gpu_va
}

fn create_buffer_slice(dev: &Device, address: u64, desc: D3D12_RESOURCE_DESC, out: *mut *mut c_void) -> i32 {
    let offset = address & 0xffff;
    let base = address - offset;
    let Some(width) = offset.checked_add(desc.Width).and_then(|end| end.checked_next_multiple_of(0x10000)) else {
        return com::E_INVALIDARG;
    };
    let (parent, gpu_base) = match shared_buffer_parent(dev, base, D3D12_RESOURCE_DESC { Width: width, ..desc }) {
        Ok(parent) => parent,
        Err(error) => {
            eprintln!("D3D12: slot 133 cannot share unaligned buffer at {address:#x}: {error}");
            return error.code().0;
        }
    };
    let slice = BufferSlice { parent, desc, xbox_va: address, offset, gpu_va: gpu_base + offset };
    let raw = Object::create_for(buffer_slice_vtable(), "ID3D12ResourceX buffer slice",
        Some(ID3D12Resource::IID.to_u128().to_le_bytes()), slice);
    // SAFETY: The validated output slot receives one owned reference.
    unsafe { out.write(raw) };
    static LOGGED: std::sync::Once = std::sync::Once::new();
    LOGGED.call_once(|| eprintln!("D3D12: created {}-byte shared buffer slice at offset {offset:#x}", desc.Width));
    com::S_OK
}

fn shared_buffer_parent(
    dev: &Device, base: u64, desc: D3D12_RESOURCE_DESC,
) -> windows::core::Result<(ID3D12Resource, u64)> {
    let mut mappings = lock(&dev.va_mappings);
    if let Some(mapping) = mappings.iter().find(|m| {
        m.xbox_va == base && m.size == desc.Width
            // SAFETY: The mapping retains the native backing resource.
            && unsafe { m.resource.GetDesc() }.Flags.contains(desc.Flags)
    }) {
        return Ok((mapping.resource.clone(), mapping.gpu_va));
    }
    let parent = placed_buffer(&dev.pc, base, &desc)?;
    // SAFETY: The backing resource is a live D3D12 buffer.
    let gpu_base = unsafe { parent.GetGPUVirtualAddress() };
    mappings.push(GpuVaMapping {
        xbox_va: base, size: desc.Width, gpu_va: gpu_base, resource: parent.clone(),
    });
    Ok((parent, gpu_base))
}

fn placed_buffer(
    pc: &ID3D12Device,
    address: u64,
    desc: &D3D12_RESOURCE_DESC,
) -> windows::core::Result<ID3D12Resource> {
    use windows::core::{Error, HRESULT};
    let invalid = |reason: &str| Error::new(HRESULT(com::E_INVALIDARG), reason);
    let at = |stage: &str, error: Error| Error::new(error.code(), format!("{stage}: {error}"));
    // SAFETY: The slice contains one initialized buffer description.
    let allocation = unsafe { pc.GetResourceAllocationInfo(0, std::slice::from_ref(desc)) };
    if allocation.SizeInBytes == u64::MAX || allocation.Alignment == 0 {
        return Err(invalid("host rejected the resource description"));
    }
    let backing = xmem::mapped_backing(address as usize, allocation.SizeInBytes as usize)
        .ok_or_else(|| invalid("buffer needs contiguous shared backing"))?;
    let device = pc.cast::<ID3D12Device3>()?;
    // SAFETY: Backing owns the live file mapping throughout open.
    let heap: ID3D12Heap = unsafe { device.OpenExistingHeapFromFileMapping(backing.handle()) }
        .map_err(|err| at("open xmem-backed heap", err))?;
    let offset = backing.offset;
    if !offset.is_multiple_of(allocation.Alignment) {
        return Err(invalid("buffer backing offset fails host heap alignment"));
    }
    // File-mapping heaps are shared across adapters on this D3D12 path.
    let mut desc = *desc;
    desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    let mut resource: Option<ID3D12Resource> = None;
    // SAFETY: The heap, offset and description refer to the validated allocation.
    unsafe {
        pc.CreatePlacedResource(
            &heap,
            offset,
            &desc,
            D3D12_RESOURCE_STATE_COMMON,
            None,
            &mut resource,
        )
    }
    .map_err(|err| at("place buffer on xmem-backed heap", err))?;
    let resource = resource.ok_or_else(|| invalid("host returned no placed resource"))?;
    // D3D12 requires the heap to outlive its placed resources. Holding it as
    // private data ties the heap reference to the returned COM object's lifetime.
    const BACKING_HEAP: GUID = GUID::from_u128(0x9c7b65ef_c0a1_4fce_afa7_051ad5cf596c);
    // SAFETY: Both COM objects are live, and the key is private to the layer.
    unsafe { resource.SetPrivateDataInterface(&BACKING_HEAP, &heap) }
        .map_err(|err| at("retain backing heap", err))?;
    Ok(resource)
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
struct FramePacing {
    interval_us: u32,
    epoch: Option<std::time::Instant>,
    offsets: [u32; 3],
    next_tick: [u64; 3],
    token: u64,
}

static FRAME_PACING: Mutex<FramePacing> = Mutex::new(FramePacing {
    interval_us: 0,
    epoch: None,
    offsets: [0; 3],
    next_tick: [0; 3],
    token: 0,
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
    if interval_us == 0 || period == 0 {
        return com::E_INVALIDARG;
    }
    let mut pacing = lock(&FRAME_PACING);
    pacing.interval_us = interval_us;
    pacing.epoch = Some(std::time::Instant::now());
    pacing.next_tick = [0; 3];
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
    if !matches!(kind, 0 | 2) {
        return com::E_INVALIDARG;
    }
    let mut pacing = lock(&FRAME_PACING);
    pacing.offsets[kind as usize] = offset_us;
    eprintln!("D3D12: frame event {kind} scheduled at +{offset_us} us");
    com::S_OK
}

/// Slot 80: WaitFrameEventX at 0x142482405 and 0x142482448.
/// Flag 2 asks for an origin token even when polling returns S_FALSE.
unsafe extern "system" fn wait_frame_event(
    _this: *mut c_void, kind: u32, timeout_ms: u32,
    wait_list: *const c_void, flags: u32, token: *mut u64,
) -> i32 {
    use std::time::Duration;
    if !matches!(kind, 0 | 2) || !wait_list.is_null() || flags & !2 != 0 {
        return com::E_INVALIDARG;
    }
    let index = kind as usize;
    let (delay, status, frame) = {
        let mut pacing = lock(&FRAME_PACING);
        let Some(epoch) = pacing.epoch else {
            return com::E_INVALIDARG;
        };
        let interval = u64::from(pacing.interval_us);
        let offset = u64::from(pacing.offsets[index]);
        let elapsed = epoch.elapsed().as_micros() as u64;
        let passed = elapsed.saturating_sub(offset) / interval;
        let tick = pacing.next_tick[index].max(passed);
        let delay = Duration::from_micros((tick * interval + offset).saturating_sub(elapsed));
        let limit = Duration::from_millis(u64::from(timeout_ms));
        let ready = delay <= limit;
        if ready {
            pacing.next_tick[index] = tick + 1;
        }
        let frame = if kind == 0 && (ready || flags & 2 != 0) {
            pacing.token += 1;
            pacing.token
        } else {
            0
        };
        (delay.min(limit), if ready { com::S_OK } else { 1 }, frame)
    };
    if !delay.is_zero() {
        std::thread::sleep(delay);
    }
    if !token.is_null() {
        // SAFETY: The caller's optional output points to a writable token.
        unsafe { token.write(frame) };
    }
    status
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

fn sanitize_resource_desc(desc: &mut D3D12_RESOURCE_DESC) {
    use windows::Win32::Graphics::Direct3D12::{
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
    };
    if desc.Layout.0 >= 4 {
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
    desc.Flags.0 &= 0xffff;
    // At 0x140344182 the Xbox depth texture carries both bits. The PC
    // runtime rejects UAV access on a depth-stencil allocation.
    if desc.Flags.contains(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        desc.Flags.0 &= !D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS.0;
    }
}

/// Slot 25, `GetResourceAllocationInfo(UINT visibleMask, UINT numResourceDescs,
/// const D3D12_RESOURCE_DESC* pResourceDescs)`: same MSVC struct-return ABI as
/// slot 26 (`rcx` = out, `rdx` = this, `r8d` = visibleMask, `r9d` = numDescs,
/// `[rsp+20h]` = descs; site `0x14034413f` / `0x140344182`). Xbox tiling
/// layouts (such as `0x105` at site `0x1403440f7`) and high Xbox flags are
/// normalized to PC defaults before forwarding.
unsafe extern "system" fn resource_allocation_info(
    out: *mut D3D12_RESOURCE_ALLOCATION_INFO,
    this: *mut c_void,
    visible_mask: u32,
    num_descs: u32,
    descs: *const D3D12_RESOURCE_DESC,
) -> *mut D3D12_RESOURCE_ALLOCATION_INFO {
    let info = if num_descs == 0 || descs.is_null() {
        D3D12_RESOURCE_ALLOCATION_INFO {
            SizeInBytes: u64::MAX,
            Alignment: 0,
        }
    } else {
        // SAFETY: Caller passes `num_descs` initialized `D3D12_RESOURCE_DESC`s.
        let mut sanitized = unsafe { std::slice::from_raw_parts(descs, num_descs as usize) }.to_vec();
        for desc in &mut sanitized {
            sanitize_resource_desc(desc);
        }
        // SAFETY: Called on a Device object with sanitized descriptors.
        let info = unsafe {
            device(this)
                .pc
                .GetResourceAllocationInfo(visible_mask, &sanitized)
        };
        if info.SizeInBytes == u64::MAX {
            static LOGGED: std::sync::Once = std::sync::Once::new();
            LOGGED.call_once(|| {
                // SAFETY: The first descriptor is initialized and readable.
                eprintln!("D3D12: slot 25 invalid allocation, mask {visible_mask:#x}, original {:?}, host {:?}", unsafe { &*descs }, sanitized[0]);
            });
        }
        info
    };
    if !out.is_null() {
        // SAFETY: The caller's buffer holds one D3D12_RESOURCE_ALLOCATION_INFO.
        unsafe { *out = info };
    }
    out
}

/// Slot 108, `GetResourceAllocationInfo1(UINT visibleMask, UINT numResourceDescs,
/// const D3D12_RESOURCE_DESC* pResourceDescs, D3D12_RESOURCE_ALLOCATION_INFO1* out1)`
/// (site `0x140abfe07`): same MSVC struct-return ABI as slot 25, plus `out1` at `[rsp+28h]`.
unsafe extern "system" fn resource_allocation_info1(
    out: *mut D3D12_RESOURCE_ALLOCATION_INFO,
    this: *mut c_void,
    visible_mask: u32,
    num_descs: u32,
    descs: *const D3D12_RESOURCE_DESC,
    infos1: *mut D3D12_RESOURCE_ALLOCATION_INFO1,
) -> *mut D3D12_RESOURCE_ALLOCATION_INFO {
    let info = if num_descs == 0 || descs.is_null() {
        D3D12_RESOURCE_ALLOCATION_INFO {
            SizeInBytes: u64::MAX,
            Alignment: 0,
        }
    } else {
        // SAFETY: Caller passes `num_descs` initialized `D3D12_RESOURCE_DESC`s.
        let mut sanitized = unsafe { std::slice::from_raw_parts(descs, num_descs as usize) }.to_vec();
        for desc in &mut sanitized {
            sanitize_resource_desc(desc);
        }
        // SAFETY: Called on a Device object.
        let pc = &unsafe { device(this) }.pc;
        let out1 = (!infos1.is_null()).then_some(infos1);
        if let Ok(dev4) = pc.cast::<ID3D12Device4>() {
            // SAFETY: Valid sanitized descriptors and optional output pointer on ID3D12Device4.
            unsafe {
                dev4.GetResourceAllocationInfo1(visible_mask, num_descs, sanitized.as_ptr(), out1)
            }
        } else {
            // SAFETY: Fallback to ID3D12Device::GetResourceAllocationInfo.
            unsafe { pc.GetResourceAllocationInfo(visible_mask, &sanitized) }
        }
    };
    if !out.is_null() {
        // SAFETY: The caller's buffer holds one D3D12_RESOURCE_ALLOCATION_INFO.
        unsafe { *out = info };
    }
    out
}

/// The game's command queue: a PC queue underneath.
pub struct CommandQueue {
    pc: ID3D12CommandQueue,
    presenter: Mutex<Option<crate::present::Presenter>>,
}

/// Slots in the Xbox command queue vtable; unknown ones are named traps.
const QUEUE_SLOTS: usize = 64;

fn queue_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<CommandQueue>(
            "ID3D12CommandQueueX",
            QUEUE_SLOTS,
            &[
                (10, queue_execute as *const () as usize),
                (16, queue_signal as *const () as usize),
                (17, queue_wait as *const () as usize),
                (18, queue_timestamp_frequency as *const () as usize),
                (32, queue_present as *const () as usize),
                (35, queue_execute_x as *const () as usize),
            ],
        )
    })
}

/// Queue slots 16/17 map the wrapped fence to the host GPU timeline.
unsafe extern "system" fn queue_signal(this: *mut c_void, wrapped: *mut c_void, value: u64) -> i32 {
    if wrapped.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Both objects were returned by the layer.
    unsafe { result(Object::<CommandQueue>::get(this).value.pc.Signal(fence(wrapped), value)) }
}

unsafe extern "system" fn queue_wait(this: *mut c_void, wrapped: *mut c_void, value: u64) -> i32 {
    if wrapped.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Both objects were returned by the layer.
    unsafe { result(Object::<CommandQueue>::get(this).value.pc.Wait(fence(wrapped), value)) }
}

pub(crate) fn wait_for_queue(queue: &ID3D12CommandQueue) -> Result<(), String> {
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
    use windows::Win32::{
        Foundation::{HANDLE, WAIT_OBJECT_0},
        System::Threading::{CreateEventW, WaitForSingleObject},
    };
    // SAFETY: The queue and fence are live throughout, and the event is owned.
    unsafe {
        let mut pc: Option<ID3D12Device> = None;
        queue.GetDevice(&mut pc).map_err(|err| err.to_string())?;
        let pc = pc.ok_or("queue returned no device")?;
        let fence: ID3D12Fence = pc
            .CreateFence(0, windows::Win32::Graphics::Direct3D12::D3D12_FENCE_FLAG_NONE)
            .map_err(|err| err.to_string())?;
        let event = OwnedHandle::from_raw_handle(CreateEventW(None, false, false, None)
            .map_err(|err| err.to_string())?.0);
        let handle = HANDLE(event.as_raw_handle());
        queue.Signal(&fence, 1).map_err(|err| err.to_string())?;
        fence.SetEventOnCompletion(1, handle).map_err(|err| err.to_string())?;
        if WaitForSingleObject(handle, 5000) != WAIT_OBJECT_0 || fence.GetCompletedValue() != 1 {
            std::mem::forget((event, fence));
            return Err("GPU completion fence timed out or the device was removed".into());
        }
    }
    Ok(())
}

/// Slot 10 submits the wrapped lists to the host. CPU-only markers are
/// published only after the GPU finishes the lists that recorded them.
unsafe extern "system" fn queue_execute(this: *mut c_void, count: u32, lists: *const *mut c_void) {
    if count == 0 {
        return;
    }
    if count > 4096 || lists.is_null() {
        eprintln!("D3D12: invalid ExecuteCommandLists array");
        return;
    }
    // SAFETY: The wrapper object and array are live throughout the call.
    let queue = &unsafe { Object::<CommandQueue>::get(this) }.value.pc;
    let wrapped = unsafe { std::slice::from_raw_parts(lists, count as usize) };
    let mut native = Vec::with_capacity(wrapped.len());
    let mut keep_alive = Vec::with_capacity(wrapped.len());
    for &list in wrapped {
        if list.is_null() {
            eprintln!("D3D12: null command list in ExecuteCommandLists");
            return;
        }
        // SAFETY: The caller passes command lists created by the layer.
        let list = &unsafe { CommandListObject::get(list) }.value;
        let segments = {
            let recording = lock(&list.recording);
            if !recording.closed {
                eprintln!("D3D12: cannot submit a command list before Close");
                crate::traps::terminate();
            }
            let mut segments = recording.previous.clone();
            segments.push(recording.active.clone());
            keep_alive.push((segments.clone(), recording.pipeline_history.clone(), recording.heaps.clone()));
            segments
        };
        for segment in segments {
            if let Some(wait) = segment.wait {
                if !native.is_empty() {
                    // SAFETY: These command lists are live and closed.
                    unsafe { queue.ExecuteCommandLists(&native) };
                    native.clear();
                }
                if let Err(error) = wait.until_ready() {
                    eprintln!("D3D12: command-list memory wait failed: {error}");
                    std::process::exit(1);
                }
            }
            if let Some(Ok((pc, _))) = segment.backend.recording.get() {
                native.push(Some(pc.clone().into()));
            }
            if !segment.markers.is_empty() {
                // SAFETY: These command lists are live and closed.
                unsafe { queue.ExecuteCommandLists(&native) };
                native.clear();
                if let Err(error) = wait_for_queue(queue).and_then(|()| segment.markers.iter().try_for_each(CpuMarker::publish)) {
                    eprintln!("D3D12: CPU marker completion failed: {error}");
                    std::process::exit(1);
                }
            }
        }
    }
    if !native.is_empty() {
        // SAFETY: These command lists are live and closed.
        unsafe { queue.ExecuteCommandLists(&native) };
        if let Err(error) = wait_for_queue(queue) {
            eprintln!("D3D12: command-list completion failed: {error}");
            std::process::exit(1);
        }
    }
    drop(keep_alive);
}

#[repr(C)]
struct PresentPlane {
    token: u64,
    count: u32,
    resources: *const *mut c_void,
    source: *const windows::Win32::Foundation::RECT,
    placement: *const [f32; 4],
    color_space: u32,
    options: [u32; 7],
}

/// Slot 32, PresentX. The title builds 72-byte planes at 0x14248232d.
unsafe extern "system" fn queue_present(
    this: *mut c_void, count: u32, planes: *const PresentPlane, _options: *const c_void,
) -> i32 {
    if count != 1 {
        return com::E_NOTIMPL;
    }
    if !is_readable_cpu_range(planes as u64, size_of::<PresentPlane>()) {
        return com::E_POINTER;
    }
    // SAFETY: The caller's plane array contains one readable entry.
    let plane = unsafe { &*planes };
    if plane.count != 1 || plane.color_space != 0 {
        return com::E_NOTIMPL;
    }
    if !is_readable_cpu_range(plane.resources as u64, size_of::<usize>()) {
        return com::E_POINTER;
    }
    // SAFETY: The plane references one native resource from the layer.
    let raw = unsafe { plane.resources.read() };
    let Some(resource) = (unsafe { ID3D12Resource::from_raw_borrowed(&raw) }) else {
        return com::E_POINTER;
    };
    let rect = if plane.source.is_null() {
        None
    } else {
        if !is_readable_cpu_range(plane.source as u64, size_of::<windows::Win32::Foundation::RECT>()) {
            return com::E_POINTER;
        }
        // SAFETY: The source rectangle is readable.
        Some(unsafe { plane.source.read() })
    };
    // SAFETY: The queue is a live layer object.
    let queue = &unsafe { Object::<CommandQueue>::get(this) }.value;
    match crate::present::Presenter::frame(&mut lock(&queue.presenter), &queue.pc, resource, rect) {
        Ok(()) => com::S_OK,
        Err(error) => {
            static LOGGED: std::sync::Once = std::sync::Once::new();
            LOGGED.call_once(|| eprintln!("D3D12: PresentX failed: {error} (source rectangle {rect:?})"));
            error.code().0
        }
    }
}

/// Slot 35 at 0x1424821dd submits lists with an Xbox frame token and
/// flags. Windows orders the lists on the underlying queue. Presentation
/// and token scheduling are separate and have not yet been mapped.
unsafe extern "system" fn queue_execute_x(
    this: *mut c_void, count: u32, lists: *const *mut c_void, _token: u64, flags: u32,
) {
    if flags & !3 != 0 {
        eprintln!("D3D12: unsupported ExecuteCommandLists2X flags {flags:#x}");
        std::process::exit(1);
    }
    // SAFETY: Same wrapped list array contract as the ordinary queue entry.
    unsafe { queue_execute(this, count, lists) };
}

/// Slot 18, GetTimestampFrequency. The caller at 0x1424841a6 divides
/// a floating-point time conversion constant by the returned ticks/second.
unsafe extern "system" fn queue_timestamp_frequency(this: *mut c_void, out: *mut u64) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Called on a live CommandQueue object with a writable UINT64.
    unsafe {
        out.write(0);
        match Object::<CommandQueue>::get(this).value.pc.GetTimestampFrequency() {
            Ok(frequency) => {
                out.write(frequency);
                com::S_OK
            }
            Err(error) => error.code().0,
        }
    }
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
    let outcome = unsafe { pc.CreateCommandQueue::<ID3D12CommandQueue>(desc) };
    check_health(pc, "create_command_queue");
    match outcome {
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
                    CommandQueue { pc: queue, presenter: Mutex::new(None) },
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
    if std::env::var_os("XBOX_COMPAT_D3D12_DEBUG").is_some() {
        let mut debug: Option<ID3D12Debug> = None;
        // SAFETY: Optional debug interface query when requested.
        if unsafe { D3D12GetDebugInterface(&mut debug) }.is_ok() {
            if let Some(d) = debug {
                // SAFETY: Valid ID3D12Debug pointer.
                unsafe { d.EnableDebugLayer() };
                eprintln!("D3D12: debug layer enabled");
            }
        } else {
            eprintln!("D3D12: debug layer unavailable");
        }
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
    if let Ok(factory) = unsafe { windows::Win32::Graphics::Dxgi::CreateDXGIFactory1::<windows::Win32::Graphics::Dxgi::IDXGIFactory4>() } {
        let luid = unsafe { pc.GetAdapterLuid() };
        if let Ok(adapter) = unsafe { factory.EnumAdapterByLuid::<windows::Win32::Graphics::Dxgi::IDXGIAdapter>(luid) } {
            if let Ok(desc) = unsafe { adapter.GetDesc() } {
                let len = desc.Description.iter().position(|&c| c == 0).unwrap_or(desc.Description.len());
                let name = String::from_utf16_lossy(&desc.Description[..len]);
                eprintln!("D3D12: adapter = {name} (vendor={:#x}, device={:#x})", desc.VendorId, desc.DeviceId);
            }
        }
    }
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
            Device {
                pc,
                params: copy,
                va_mappings: Arc::default(),
            },
        )
    };
    com::S_OK
}

unsafe extern "system" fn serialize_versioned_root_signature(
    desc: *const D3D12_VERSIONED_ROOT_SIGNATURE_DESC,
    blob: *mut *mut c_void,
    error_blob: *mut *mut c_void,
) -> i32 {
    if blob.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: `blob` (and optional `error_blob`) are writable output slots.
    unsafe {
        blob.write(ptr::null_mut());
        if !error_blob.is_null() {
            error_blob.write(ptr::null_mut());
        }
    }
    if desc.is_null() {
        return com::E_INVALIDARG;
    }
    let mut out_blob: Option<ID3DBlob> = None;
    let mut out_err: Option<ID3DBlob> = None;
    let err_slot = (!error_blob.is_null()).then_some(&mut out_err as *mut Option<ID3DBlob>);
    // SAFETY: Valid root signature description and output blob pointers.
    let outcome = unsafe { D3D12SerializeVersionedRootSignature(desc, &mut out_blob, err_slot) };
    if let Some(err) = out_err {
        // SAFETY: `ID3DBlob` buffer pointer and size are valid for the blob's lifetime.
        let msg = unsafe {
            std::slice::from_raw_parts(err.GetBufferPointer().cast::<u8>(), err.GetBufferSize())
        };
        eprintln!(
            "D3D12: D3D12SerializeVersionedRootSignature message: {}",
            String::from_utf8_lossy(msg).trim()
        );
        if !error_blob.is_null() {
            // SAFETY: Transfer one COM reference to caller's error blob slot.
            unsafe { error_blob.write(err.into_raw()) };
        }
    }
    match outcome {
        Ok(()) => {
            if let Some(b) = out_blob {
                // SAFETY: Transfer one COM reference to `blob`.
                unsafe { blob.write(b.into_raw()) };
            }
            com::S_OK
        }
        Err(err) => err.code().0,
    }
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
    mirror: std::sync::Arc<FenceMirror>,
    watcher: OnceLock<bool>,
}

struct FenceMirror {
    value: std::sync::atomic::AtomicU64,
    refresh: Mutex<()>,
}

impl FenceMirror {
    fn refresh(&self, native: &ID3D12Fence) -> u64 {
        let _guard = lock(&self.refresh);
        // SAFETY: Native is a live D3D12 fence.
        let value = unsafe { native.GetCompletedValue() };
        self.value.store(value, std::sync::atomic::Ordering::Release);
        value
    }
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
                (12, fence_value_address as *const () as usize),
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
                    Fence {
                        pc: fence,
                        mirror: std::sync::Arc::new(FenceMirror {
                            value: std::sync::atomic::AtomicU64::new(initial),
                            refresh: Mutex::new(()),
                        }),
                        watcher: OnceLock::new(),
                    },
                )
            };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

unsafe extern "system" fn fence_completed_value(this: *mut c_void) -> u64 {
    // SAFETY: Called on a Fence object.
    let fence = &unsafe { Object::<Fence>::get(this) }.value;
    fence.mirror.refresh(&fence.pc)
}

/// Slot 12 exposes a stable address for the inline CPU reads at
/// 0x144fb0aec. The native fence still owns queue waits and signals.
unsafe extern "system" fn fence_value_address(this: *mut c_void) -> *const u64 {
    // SAFETY: Called on a live Fence object.
    let fence = &unsafe { Object::<Fence>::get(this) }.value;
    fence.mirror.refresh(&fence.pc);
    if !fence.watcher.get_or_init(|| {
        let weak = std::sync::Arc::downgrade(&fence.mirror);
        let native = fence.pc.clone();
        std::thread::Builder::new()
            .name("xbox-fence-mirror".into())
            .spawn(move || {
                while let Some(mirror) = weak.upgrade() {
                    if mirror.refresh(&native) == u64::MAX {
                        break;
                    }
                    drop(mirror);
                    std::thread::sleep(std::time::Duration::from_millis(1));
                }
            })
            .map_err(|error| eprintln!("D3D12: could not start the fence mirror: {error}"))
            .is_ok()
    }) {
        std::process::exit(1);
    }
    fence.mirror.value.as_ptr()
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
    let fence = &unsafe { Object::<Fence>::get(this) }.value;
    // SAFETY: The native fence remains live through the signal.
    match unsafe { fence.pc.Signal(value) } {
        Ok(()) => {
            fence.mirror.refresh(&fence.pc);
            com::S_OK
        }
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
    kind: D3D12_COMMAND_LIST_TYPE,
    // PC D3D12 owns command memory and does not request Xbox allocation packets.
    memory_provider: Mutex<Option<(usize, usize)>>,
}

pub struct CommandList {
    recording: Mutex<ListRecording>,
    node_mask: u32,
    va_mappings: Arc<Mutex<Vec<GpuVaMapping>>>,
}

#[repr(C)]
struct XboxListFields {
    preamble: [u64; 2],
    cursor: u64,
    limits: [u64; 4],
    inline_state: [u64; (0x600 - 0x40) / 8],
}

impl XboxListFields {
    const EMPTY: Self = Self {
        preamble: [0; 2],
        cursor: 0,
        limits: [0; 4],
        inline_state: [0; (0x600 - 0x40) / 8],
    };
}

type CommandListObject = Object<CommandList, UnsafeCell<XboxListFields>>;
const _: () = {
    use std::mem::offset_of;
    let prefix = offset_of!(CommandListObject, prefix);
    assert!(prefix + offset_of!(XboxListFields, cursor) == 0x18);
    assert!(prefix + offset_of!(XboxListFields, limits) == 0x20);
    assert!(prefix + size_of::<XboxListFields>() == 0x600);
};

impl CommandList {
    fn into_com(self, iid: Option<[u8; 16]>) -> *mut c_void {
        // The title compares +0x18 with its inline command limits, including
        // +0x30 at 0x14003258a. Zero cursor and limits route those calls through
        // the vtable. The title still writes inline state at +0x544..+0x564.
        CommandListObject::create_with_prefix(
            list_vtable(),
            "ID3D12GraphicsCommandListX",
            iid,
            self,
            UnsafeCell::new(XboxListFields::EMPTY),
        )
    }
}

struct ListRecording {
    active: ListSegment,
    previous: Vec<ListSegment>,
    closed: bool,
    initial_pso: Option<ID3D12PipelineState>,
    pipeline_history: Vec<ID3D12PipelineState>,
    heaps: Vec<Option<ID3D12DescriptorHeap>>,
    topology: Option<D3D_PRIMITIVE_TOPOLOGY>,
    viewports: Vec<D3D12_VIEWPORT>,
    scissors: Vec<RECT>,
    index_view: Option<D3D12_INDEX_BUFFER_VIEW>,
    render_targets: RenderTargets,
    graphics_root: Option<ID3D12RootSignature>,
    root_views: Vec<RootView>,
    force_pixel_depth_order: bool,
    blend_factor: Option<[f32; 4]>,
    stencil_ref: u32,
    depth_bounds: Option<DepthBounds>,
    quad_sample_mask: u64,
    shading_rate: Option<ShadingRate>,
}

#[derive(Default)]
struct RenderTargets {
    colors: Option<ID3D12DescriptorHeap>,
    depth: Option<ID3D12DescriptorHeap>,
    color_count: u32,
    depth_bound: bool,
}

impl RenderTargets {
    unsafe fn apply(&self, list: &ID3D12GraphicsCommandList) {
        // SAFETY: Bound descriptors were copied into the owned CPU heaps.
        unsafe {
            let colors = (self.color_count != 0).then(|| self.colors.as_ref().unwrap().GetCPUDescriptorHandleForHeapStart());
            let depth = self.depth_bound.then(|| self.depth.as_ref().unwrap().GetCPUDescriptorHandleForHeapStart());
            list.OMSetRenderTargets(self.color_count, colors.as_ref().map(ptr::from_ref), true, depth.as_ref().map(ptr::from_ref));
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
struct ShadingRate {
    rate: D3D12_SHADING_RATE,
    combiners: [D3D12_SHADING_RATE_COMBINER; 2],
}

impl ShadingRate {
    const FULL: Self = Self {
        rate: D3D12_SHADING_RATE_1X1,
        combiners: [D3D12_SHADING_RATE_COMBINER_PASSTHROUGH; 2],
    };

    fn supported(self, device: &ID3D12Device) -> bool {
        use windows::Win32::Graphics::Direct3D12::{
            D3D12_FEATURE_D3D12_OPTIONS6, D3D12_FEATURE_D3D12_OPTIONS10,
            D3D12_FEATURE_DATA_D3D12_OPTIONS6, D3D12_FEATURE_DATA_D3D12_OPTIONS10,
            D3D12_VARIABLE_SHADING_RATE_TIER_2, D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED,
        };

        let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS6::default();
        // SAFETY: The feature identifier matches the output struct and size.
        let queried = unsafe {
            device.CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS6,
                ptr::from_mut(&mut options).cast(),
                size_of_val(&options) as u32,
            )
        };
        if queried.is_err() || options.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED {
            return false;
        }
        let valid_rate = match self.rate.0 {
            0 | 1 | 4 | 5 => true,
            6 | 9 | 10 => options.AdditionalShadingRatesSupported.as_bool(),
            _ => false,
        };
        if !valid_rate || !self.combiners.iter().all(|combiner| (0..=4).contains(&combiner.0)) {
            return false;
        }
        if self.combiners == Self::FULL.combiners {
            return true;
        }
        if options.VariableShadingRateTier.0 < D3D12_VARIABLE_SHADING_RATE_TIER_2.0 {
            return false;
        }
        if self.combiners.iter().all(|combiner| combiner.0 != 4) {
            return true;
        }
        let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS10::default();
        // SAFETY: The feature identifier matches the output struct and size.
        let queried = unsafe {
            device.CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS10,
                ptr::from_mut(&mut options).cast(),
                size_of_val(&options) as u32,
            )
        };
        queried.is_ok() && options.VariableRateShadingSumCombinerSupported.as_bool()
    }

    fn apply(self, list: &ID3D12GraphicsCommandList) -> windows::core::Result<()> {
        let list = list.cast::<ID3D12GraphicsCommandList5>()?;
        // SAFETY: The list is recording and the array has the required two entries.
        unsafe { list.RSSetShadingRate(self.rate, Some(self.combiners.as_ptr())) };
        Ok(())
    }
}

#[derive(Clone)]
struct ListSegment {
    backend: Arc<SegmentBackend>,
    markers: Vec<CpuMarker>,
    wait: Option<ValueWait>,
}

struct SegmentBackend {
    device: ID3D12Device,
    node_mask: u32,
    kind: D3D12_COMMAND_LIST_TYPE,
    pso: Option<ID3D12PipelineState>,
    recording: OnceLock<windows::core::Result<(ID3D12GraphicsCommandList, ID3D12CommandAllocator)>>,
}

impl SegmentBackend {
    fn deferred(device: &ID3D12Device, node_mask: u32, kind: D3D12_COMMAND_LIST_TYPE, pso: Option<&ID3D12PipelineState>) -> Self {
        Self { device: device.clone(), node_mask, kind, pso: pso.cloned(), recording: OnceLock::new() }
    }

    fn start(&self) -> windows::core::Result<&(ID3D12GraphicsCommandList, ID3D12CommandAllocator)> {
        self.recording.get_or_init(|| fresh_command_list(&self.device, self.node_mask, self.kind, self.pso.as_ref()))
            .as_ref().map_err(Clone::clone)
    }
}

impl ListSegment {
    fn pc(&self) -> &ID3D12GraphicsCommandList {
        match self.backend.start() {
            Ok((pc, _)) => pc,
            Err(error) => {
                eprintln!("D3D12: could not begin native command recording: {error}");
                crate::traps::terminate();
            }
        }
    }
}

#[derive(Clone, Copy)]
struct ValueWait {
    address: usize,
    reference: u64,
}

impl ValueWait {
    fn until_ready(self) -> Result<(), String> {
        use std::{sync::atomic::{AtomicU64, Ordering}, time::{Duration, Instant}};
        let start = Instant::now();
        loop {
            if !is_writable_marker(self.address, 8) {
                return Err("unavailable wait address".into());
            }
            // SAFETY: Caller owns the aligned shared value through submission.
            let value = unsafe { AtomicU64::from_ptr(self.address as *mut u64) }.load(Ordering::Acquire);
            if value >= self.reference {
                return Ok(());
            }
            if start.elapsed() >= Duration::from_secs(5) {
                return Err(format!("{:#x}: {value:#x} is below {:#x}", self.address, self.reference));
            }
            std::thread::sleep(Duration::from_millis(1));
        }
    }
}

/// Allocator slot 8 is Reset in PC numbering.
fn allocator_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<CommandAllocator>(
            "ID3D12CommandAllocatorX",
            ALLOCATOR_SLOTS,
            &[
                (8, allocator_reset as *const () as usize),
                (9, allocator_set_memory_provider as *const () as usize),
            ],
        )
    })
}

/// Slot 9 registers a command-memory provider and its context. At
/// 0x1401884fe the callback is 0x14555df10, which allocates an aligned block
/// and records it in the context. The PC allocator owns its command memory.
unsafe extern "system" fn allocator_set_memory_provider(
    this: *mut c_void,
    provider: *const c_void,
    context: *mut c_void,
) {
    // SAFETY: The method is called on a live CommandAllocator object.
    let allocator = &unsafe { Object::<CommandAllocator>::get(this) }.value;
    *lock(&allocator.memory_provider) =
        (!provider.is_null()).then_some((provider as usize, context as usize));
}

/// Command list slots 9 (Close) and 10 (Reset) in PC numbering.
fn list_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable_with_prefix::<CommandList, UnsafeCell<XboxListFields>>(
            "ID3D12GraphicsCommandListX",
            LIST_SLOTS,
            &[
                (9, list_close as *const () as usize),
                (10, list_reset as *const () as usize),
                (12, list_draw_instanced as *const () as usize),
                (13, list_draw_indexed_instanced as *const () as usize),
                (20, list_set_primitive_topology as *const () as usize),
                (21, list_set_viewports as *const () as usize),
                (22, list_set_scissors as *const () as usize),
                (23, list_set_blend_factor as *const () as usize),
                (24, list_set_stencil_ref as *const () as usize),
                (25, list_set_pipeline_state as *const () as usize),
                (32, list_set_descriptor_heaps as *const () as usize),
                (34, list_set_graphics_root_signature as *const () as usize),
                (44, list_set_graphics_root_srv as *const () as usize),
                (46, list_set_graphics_root_uav as *const () as usize),
                (47, list_set_index_buffer as *const () as usize),
                (50, list_set_render_targets as *const () as usize),
                (52, list_clear_render_target as *const () as usize),
                (70, list_set_depth_bounds as *const () as usize),
                (71, list_write_cpu_marker as *const () as usize),
                (72, list_write_timestamp as *const () as usize),
                (74, list_wait_for_value as *const () as usize),
                (75, list_set_pixel_shader_depth_force_order as *const () as usize),
                (126, list_set_shading_rate as *const () as usize),
                (131, list_gpu_register as *const () as usize),
                (132, list_gpu_register as *const () as usize),
                (139, list_reset_x as *const () as usize),
                (142, list_set_quad_sample_mask as *const () as usize),
                (146, list_barrier_groups as *const () as usize),
            ],
        )
    })
}

fn result(outcome: windows::core::Result<()>) -> i32 {
    outcome.map_or_else(|err| err.code().0, |()| com::S_OK)
}

/// Slot 25 binds a pipeline created by the compatibility device.
unsafe extern "system" fn list_set_pipeline_state(this: *mut c_void, pipeline: *mut c_void) {
    // SAFETY: Read the interface header only after verifying its span.
    let is_wrapped = is_readable_cpu_range(pipeline as u64, size_of::<usize>())
        && unsafe { pipeline.cast::<*const usize>().read_unaligned() } == pipeline_state_vtable().as_ptr();
    if !is_wrapped {
        eprintln!("D3D12: SetPipelineState requires a compatible pipeline");
        crate::traps::terminate();
    }
    // SAFETY: The caller passes a live wrapped list and pipeline.
    let list = &unsafe { CommandListObject::get(this) }.value;
    let pc = &unsafe { Object::<PipelineState>::get(pipeline) }.value.pc;
    let mut recording = lock(&list.recording);
    // SAFETY: The native list is recording and both objects are live.
    unsafe { recording.active.pc().SetPipelineState(pc) };
    if !recording.pipeline_history.contains(pc) {
        recording.pipeline_history.push(pc.clone());
    }
    recording.initial_pso = Some(pc.clone());
}

impl ListRecording {
    fn new(
        backend: SegmentBackend,
        initial_pso: Option<ID3D12PipelineState>,
    ) -> Self {
        Self {
            active: ListSegment { backend: Arc::new(backend), markers: Vec::new(), wait: None },
            previous: Vec::new(),
            closed: false,
            initial_pso,
            pipeline_history: Vec::new(),
            heaps: Vec::new(),
            topology: None,
            viewports: Vec::new(),
            scissors: Vec::new(),
            index_view: None,
            render_targets: RenderTargets::default(),
            graphics_root: None,
            root_views: Vec::new(),
            force_pixel_depth_order: false,
            blend_factor: None,
            stencil_ref: 0,
            depth_bounds: None,
            quad_sample_mask: u64::MAX,
            shading_rate: None,
        }
    }

    fn draw_list(&self, call: &str, index_range: Option<(u32, u32)>) -> &ID3D12GraphicsCommandList {
        use windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT_R16_UINT;
        let unsupported = if self.force_pixel_depth_order {
            Some("Xbox pixel shader depth ordering requires a translated pipeline")
        } else if self.quad_sample_mask != u64::MAX {
            Some("an Xbox quad sample mask requires a translated pipeline")
        } else if self.root_views.iter().any(|view| view.native.is_none()) {
            Some("a root shader view has no mapped GPU address")
        } else if self.initial_pso.is_none() {
            Some("no compatible pipeline state is bound")
        } else if index_range.is_some_and(|(first, count)| {
            !self.index_view.is_some_and(|view| {
                let stride = if view.Format == DXGI_FORMAT_R16_UINT { 2 } else { 4 };
                u64::from(first) + u64::from(count) <= u64::from(view.SizeInBytes / stride)
            })
        }) {
            Some("indices are outside a bound PC index buffer")
        } else {
            None
        };
        if let Some(reason) = unsupported {
            let callers = crate::crash::callers(0, 3);
            eprintln!("D3D12: {call} blocked: {reason} (from {})", callers.join(" <- "));
            crate::traps::terminate();
        }
        self.active.pc()
    }
}

/// Slot 12: DrawInstanced(vertices, instances, firstVertex, firstInstance).
unsafe extern "system" fn list_draw_instanced(
    this: *mut c_void,
    vertices: u32,
    instances: u32,
    first_vertex: u32,
    first_instance: u32,
) {
    // SAFETY: The method is called on a live wrapped command list.
    let recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    let pc = recording.draw_list("DrawInstanced", None);
    // SAFETY: The active list is recording and a compatible PSO is bound.
    unsafe { pc.DrawInstanced(vertices, instances, first_vertex, first_instance) };
}

/// Slot 13: DrawIndexedInstanced, including the signed base vertex.
unsafe extern "system" fn list_draw_indexed_instanced(
    this: *mut c_void,
    indices: u32,
    instances: u32,
    first_index: u32,
    base_vertex: i32,
    first_instance: u32,
) {
    // SAFETY: The method is called on a live wrapped command list.
    let recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    let pc = recording.draw_list("DrawIndexedInstanced", Some((first_index, indices)));
    // SAFETY: The active list is recording and a compatible PSO is bound.
    unsafe { pc.DrawIndexedInstanced(indices, instances, first_index, base_vertex, first_instance) };
}

/// Slot 20: IASetPrimitiveTopology. At 0x1400325ba the caller passes
/// the primitive type in EDX. The PC list takes the same topology enum.
unsafe extern "system" fn list_set_primitive_topology(this: *mut c_void, topology: i32) {
    let topology = D3D_PRIMITIVE_TOPOLOGY(topology);
    // SAFETY: The method is called on a live wrapped command list.
    let mut recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    // SAFETY: The active command list is recording.
    unsafe { recording.active.pc().IASetPrimitiveTopology(topology) };
    recording.topology = Some(topology);
}

/// Slot 21 forwards the viewport array with the PC D3D12 layout.
unsafe extern "system" fn list_set_viewports(this: *mut c_void, count: u32, values: *const D3D12_VIEWPORT) {
    // SAFETY: Live wrapped list and count readable viewports on non-empty input.
    unsafe {
        let viewports = rasterizer_array(count, values);
        let mut recording = lock(&CommandListObject::get(this).value.recording);
        recording.active.pc().RSSetViewports(viewports);
        recording.viewports.clear();
        recording.viewports.extend_from_slice(viewports);
    }
}

/// Slot 22 forwards the scissor array with the PC D3D12 layout.
unsafe extern "system" fn list_set_scissors(this: *mut c_void, count: u32, values: *const RECT) {
    // SAFETY: Live wrapped list and count readable rectangles on non-empty input.
    unsafe {
        let scissors = rasterizer_array(count, values);
        let mut recording = lock(&CommandListObject::get(this).value.recording);
        recording.active.pc().RSSetScissorRects(scissors);
        recording.scissors.clear();
        recording.scissors.extend_from_slice(scissors);
    }
}

unsafe fn rasterizer_array<'a, T>(count: u32, values: *const T) -> &'a [T] {
    if count == 0 {
        return &[];
    }
    if count > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE || values.is_null() {
        eprintln!("D3D12: invalid rasterizer array (count {count})");
        crate::traps::terminate();
    }
    // SAFETY: Caller owns the validated array for the returned slice's lifetime.
    unsafe { std::slice::from_raw_parts(values, count as usize) }
}

/// Slot 23 passes four floats at 0x140032a06. A null array restores the default.
unsafe extern "system" fn list_set_blend_factor(this: *mut c_void, factor: *const [f32; 4]) {
    // SAFETY: The method is called on a live list with a null pointer or four floats.
    unsafe {
        let mut recording = lock(&CommandListObject::get(this).value.recording);
        let factor = factor.as_ref();
        recording.active.pc().OMSetBlendFactor(factor);
        recording.blend_factor = factor.copied();
    }
}

/// Slot 24 forwards the stencil reference passed in EDX at 0x14003299b.
unsafe extern "system" fn list_set_stencil_ref(this: *mut c_void, reference: u32) {
    // SAFETY: The method is called on a live list.
    unsafe {
        let mut recording = lock(&CommandListObject::get(this).value.recording);
        recording.active.pc().OMSetStencilRef(reference);
        recording.stencil_ref = reference;
    }
}

/// Depth-bounds range recorded by slot 70.
#[derive(Clone, Copy, PartialEq)]
struct DepthBounds {
    min: f32,
    max: f32,
}

impl DepthBounds {
    /// PC D3D12 default and the title's fallback pair at 0x146159bc0.
    const DEFAULT: Self = Self { min: 0.0, max: 1.0 };

    /// Forwards the range through ID3D12GraphicsCommandList1 when the
    /// adapter reports DepthBoundsTestSupported. Without that capability no
    /// native pipeline can enable the test, so the range has no effect.
    fn apply(self, list: &ID3D12GraphicsCommandList) {
        use windows::Win32::Graphics::Direct3D12::{
            ID3D12GraphicsCommandList1, D3D12_FEATURE_D3D12_OPTIONS2, D3D12_FEATURE_DATA_D3D12_OPTIONS2,
        };
        static SUPPORTED: OnceLock<bool> = OnceLock::new();
        let supported = *SUPPORTED.get_or_init(|| {
            let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS2::default();
            // SAFETY: The feature identifier matches the output struct and size.
            let queried = unsafe {
                let mut device: Option<ID3D12Device> = None;
                list.GetDevice(&mut device).and_then(|()| {
                    device.ok_or_else(|| windows::core::Error::from(windows::core::HRESULT(com::E_INVALIDARG)))?
                        .CheckFeatureSupport(
                            D3D12_FEATURE_D3D12_OPTIONS2,
                            ptr::from_mut(&mut options).cast(),
                            size_of_val(&options) as u32,
                        )
                })
            };
            let supported = queried.is_ok() && options.DepthBoundsTestSupported.as_bool();
            if !supported {
                eprintln!("D3D12: adapter lacks depth-bounds testing; slot 70 ranges are recorded only");
            }
            supported
        });
        if !supported {
            return;
        }
        match list.cast::<ID3D12GraphicsCommandList1>() {
            // SAFETY: The list is recording and the capability is present.
            Ok(list) => unsafe { list.OMSetDepthBounds(self.min, self.max) },
            Err(error) => eprintln!("D3D12: depth bounds need ID3D12GraphicsCommandList1: {error}"),
        }
    }
}

/// Slot 70: OMSetDepthBounds-shaped (min, max). At 0x140033390 the title
/// loads a float pair from [list state+0x12370], or (0.0, 1.0) from
/// 0x146159bc0, into XMM1 and its high lane into XMM2, then calls +0x230.
/// It caches the pair at +0x123f0 and skips the call when it is unchanged.
unsafe extern "system" fn list_set_depth_bounds(this: *mut c_void, min: f32, max: f32) {
    let bounds = DepthBounds { min, max };
    // SAFETY: The method is called on a live wrapped command list.
    let mut recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    if recording.depth_bounds.unwrap_or(DepthBounds::DEFAULT) == bounds {
        return;
    }
    bounds.apply(recording.active.pc());
    recording.depth_bounds = (bounds != DepthBounds::DEFAULT).then_some(bounds);
}

/// Slot 142 receives a quad-wide sample mask in RDX at 0x1400329e3.
/// Only the default unmasked state works with a native PC pipeline so far.
unsafe extern "system" fn list_set_quad_sample_mask(this: *mut c_void, mask: u64) {
    // SAFETY: The method is called on a live list.
    let mut recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    recording.quad_sample_mask = mask;
    if mask != u64::MAX {
        static REPORTED: std::sync::Once = std::sync::Once::new();
        REPORTED.call_once(|| eprintln!("D3D12: recorded Xbox quad sample mask {mask:#018x}"));
    }
}

/// Slot 34: binds the native root signature passed at 0x1400327c5.
unsafe extern "system" fn list_set_graphics_root_signature(
    this: *mut c_void,
    root: *mut c_void,
) {
    // SAFETY: Device slot 16 returns native root-signature objects to the caller.
    let root = unsafe { ID3D12RootSignature::from_raw_borrowed(&root) };
    // SAFETY: The method is called on a live wrapped command list.
    let mut recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    // SAFETY: The active list is recording and root is either null or live.
    unsafe { recording.active.pc().SetGraphicsRootSignature(root) };
    // A different root signature invalidates the PC root arguments.
    if recording.graphics_root.as_ref() != root {
        recording.root_views.clear();
    }
    recording.graphics_root = root.cloned();
}

/// Root parameter types per native root signature, keyed by its interface
/// pointer. Root arguments are validated against these before they reach the
/// driver, which removes the device on a type mismatch.
fn root_parameters() -> &'static Mutex<std::collections::HashMap<usize, Vec<i32>>> {
    static TYPES: OnceLock<Mutex<std::collections::HashMap<usize, Vec<i32>>>> = OnceLock::new();
    TYPES.get_or_init(Mutex::default)
}

fn record_root_parameters(sig: &ID3D12RootSignature, blob: &[u8]) {
    use windows::Win32::Graphics::Direct3D12::{D3D12CreateRootSignatureDeserializer, ID3D12RootSignatureDeserializer};
    // SAFETY: The blob was just accepted by CreateRootSignature and the
    // returned description lives as long as the deserializer.
    let types = unsafe {
        let mut raw = ptr::null_mut();
        D3D12CreateRootSignatureDeserializer(blob.as_ptr().cast(), blob.len(), &ID3D12RootSignatureDeserializer::IID, &mut raw)
            .ok()
            .map(|()| ID3D12RootSignatureDeserializer::from_raw(raw))
            .and_then(|deserializer| {
                let desc = deserializer.GetRootSignatureDesc().as_ref()?;
                let params = if desc.NumParameters == 0 {
                    &[][..]
                } else {
                    std::slice::from_raw_parts(desc.pParameters, desc.NumParameters as usize)
                };
                Some(params.iter().map(|param| param.ParameterType.0).collect::<Vec<_>>())
            })
    };
    match types {
        Some(types) => { lock(root_parameters()).insert(sig.as_raw() as usize, types); }
        None => eprintln!("D3D12: could not read root parameters of a created root signature"),
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum RootViewKind {
    ShaderResource,
    UnorderedAccess,
}

/// A root SRV or UAV argument translated to a native GPU address, absent
/// when no registered range covers the title's address. A null address is
/// forwarded as null, which D3D12 accepts for unreferenced root views.
#[derive(Clone, Copy)]
struct RootView {
    kind: RootViewKind,
    index: u32,
    native: Option<u64>,
}

impl RootView {
    fn apply(&self, list: &ID3D12GraphicsCommandList) {
        let Some(address) = self.native else { return };
        // SAFETY: The list is recording and the address lies in a buffer
        // retained by the device's VA mappings.
        unsafe {
            match self.kind {
                RootViewKind::ShaderResource => list.SetGraphicsRootShaderResourceView(self.index, address),
                RootViewKind::UnorderedAccess => list.SetGraphicsRootUnorderedAccessView(self.index, address),
            }
        }
    }
}

/// Root views carry no size. One dword is the smallest raw access a shader
/// can make through them, so the start of that dword must be mapped.
const ROOT_VIEW_MIN_BYTES: u64 = 4;

fn set_graphics_root_view(this: *mut c_void, kind: RootViewKind, index: u32, xbox: u64) {
    // SAFETY: The method is called on a live wrapped command list.
    let list = &unsafe { CommandListObject::get(this) }.value;
    let native = if xbox == 0 {
        Some(0)
    } else {
        let mappings = lock(&list.va_mappings);
        mappings.iter().find_map(|mapping| mapping.translate(xbox, ROOT_VIEW_MIN_BYTES))
            .or_else(|| mappings.iter().any(|mapping| mapping.contains_native(xbox, ROOT_VIEW_MIN_BYTES)).then_some(xbox))
    };
    if native.is_none() {
        eprintln!("D3D12: root {kind:?} view {index} at Xbox VA {xbox:#x} has no supported mapping");
    }
    let mut recording = lock(&list.recording);
    let expected = match kind {
        RootViewKind::ShaderResource => windows::Win32::Graphics::Direct3D12::D3D12_ROOT_PARAMETER_TYPE_SRV.0,
        RootViewKind::UnorderedAccess => windows::Win32::Graphics::Direct3D12::D3D12_ROOT_PARAMETER_TYPE_UAV.0,
    };
    let declared = recording.graphics_root.as_ref()
        .and_then(|root| lock(root_parameters()).get(&(root.as_raw() as usize)).map(|types| types.get(index as usize).copied()));
    let native = match declared {
        Some(Some(declared)) if declared == expected => native,
        Some(declared) => {
            eprintln!("D3D12: root {kind:?} view {index} at Xbox VA {xbox:#x} does not match root parameter type {declared:?}");
            None
        }
        None if recording.graphics_root.is_none() => {
            eprintln!("D3D12: root {kind:?} view {index} bound without a root signature");
            None
        }
        None => native,
    };
    let view = RootView { kind, index, native };
    view.apply(recording.active.pc());
    recording.root_views.retain(|bound| bound.index != index);
    recording.root_views.push(view);
}

/// Slot 44: SetGraphicsRootShaderResourceView(root index, GPU VA). At
/// 0x140032321 the title loops over a contiguous root range: EDX is the
/// first index from [rbp+58h] plus the counter, R8 the address from
/// [rsi+r14*8+0DA40h]. Xbox slots past 25 sit four above PC numbering
/// (32 → 28, 34 → 30, 47 → 43, 50 → 46), giving PC slot 40.
unsafe extern "system" fn list_set_graphics_root_srv(this: *mut c_void, index: u32, address: u64) {
    set_graphics_root_view(this, RootViewKind::ShaderResource, index, address);
}

/// Slot 46: SetGraphicsRootUnorderedAccessView, PC slot 42. The loop after
/// slot 44, at 0x1400323e0, takes indices from [rbp+5Ah] and addresses from
/// [rsi+r14*8+0DA80h] with the same register layout.
unsafe extern "system" fn list_set_graphics_root_uav(this: *mut c_void, index: u32, address: u64) {
    set_graphics_root_view(this, RootViewKind::UnorderedAccess, index, address);
}

/// Slot 47 takes a possibly null view. At 0x1400328b8 the caller supplies
/// GPU address, byte size and format (DXGI R16_UINT or R32_UINT).
unsafe extern "system" fn list_set_index_buffer(this: *mut c_void, view: *const D3D12_INDEX_BUFFER_VIEW) {
    use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R32_UINT};
    // SAFETY: The method is called on a live wrapped command list.
    let list = &unsafe { CommandListObject::get(this) }.value;
    let mut recording = lock(&list.recording);
    // SAFETY: The caller passes a null pointer or one readable index view.
    let view = unsafe { view.as_ref() }.copied();
    let translated = view.filter(|view| view.SizeInBytes != 0).and_then(|view| {
        let stride = match view.Format {
            DXGI_FORMAT_R16_UINT => 2,
            DXGI_FORMAT_R32_UINT => 4,
            _ => return None,
        };
        let mappings = lock(&list.va_mappings);
        let size = u64::from(view.SizeInBytes);
        let address = mappings.iter().find_map(|mapping| mapping.translate(view.BufferLocation, size))
            .or_else(|| mappings.iter().any(|mapping| mapping.contains_native(view.BufferLocation, size))
                .then_some(view.BufferLocation))?;
        (address.is_multiple_of(stride) && u64::from(view.SizeInBytes).is_multiple_of(stride))
            .then_some(D3D12_INDEX_BUFFER_VIEW { BufferLocation: address, ..view })
    });
    if let Some(view) = view.filter(|view| view.SizeInBytes != 0 && translated.is_none()) {
        eprintln!("D3D12: index buffer at Xbox VA {:#x} has no supported mapping ({view:?})", view.BufferLocation);
    }
    // SAFETY: The translated view refers to a buffer retained by the list's mappings.
    unsafe { recording.active.pc().IASetIndexBuffer(translated.as_ref().map(ptr::from_ref)) };
    recording.index_view = translated;
}

/// Slot 50 uses the PC layout of CPU RTV and DSV descriptor handles.
unsafe extern "system" fn list_set_render_targets(
    this: *mut c_void,
    count: u32,
    colors: *const D3D12_CPU_DESCRIPTOR_HANDLE,
    contiguous: i32,
    depth: *const D3D12_CPU_DESCRIPTOR_HANDLE,
) {
    use windows::Win32::Graphics::Direct3D12::{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, D3D12_DESCRIPTOR_HEAP_TYPE_RTV};
    if count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (count != 0 && colors.is_null()) {
        eprintln!("D3D12: invalid render target array (count {count})");
        crate::traps::terminate();
    }
    // SAFETY: The method is called on a live list with the specified source descriptors.
    let result = unsafe {
        let mut recording = lock(&CommandListObject::get(this).value.recording);
        let recording = &mut *recording;
        let list = recording.active.pc();
        let targets = &mut recording.render_targets;
        (|| -> windows::core::Result<()> {
            let mut device: Option<ID3D12Device> = None;
            list.GetDevice(&mut device)?;
            let device = device.ok_or_else(|| windows::core::Error::from_hresult(windows::core::HRESULT(com::E_POINTER)))?;
            if count != 0 {
                let kind = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                if targets.colors.is_none() {
                    targets.colors = Some(device.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                        Type: kind, NumDescriptors: D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT,
                        ..Default::default()
                    })?);
                }
                let base = targets.colors.as_ref().unwrap().GetCPUDescriptorHandleForHeapStart();
                if contiguous != 0 {
                    device.CopyDescriptorsSimple(count, base, colors.read(), kind);
                } else {
                    let increment = device.GetDescriptorHandleIncrementSize(kind) as usize;
                    for index in 0..count as usize {
                        let dest = D3D12_CPU_DESCRIPTOR_HANDLE { ptr: base.ptr + index * increment };
                        device.CopyDescriptorsSimple(1, dest, colors.add(index).read(), kind);
                    }
                }
            }
            if !depth.is_null() {
                let kind = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
                if targets.depth.is_none() {
                    targets.depth = Some(device.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                        Type: kind, NumDescriptors: 1, ..Default::default()
                    })?);
                }
                let dest = targets.depth.as_ref().unwrap().GetCPUDescriptorHandleForHeapStart();
                device.CopyDescriptorsSimple(1, dest, depth.read(), kind);
            }
            targets.color_count = count;
            targets.depth_bound = !depth.is_null();
            targets.apply(list);
            Ok(())
        })()
    };
    if let Err(error) = result {
        eprintln!("D3D12: could not bind the render targets: {error}");
        crate::traps::terminate();
    }
}

/// Slot 75 records a rasterization override, which only takes effect on draws.
/// The title passes a boolean at 0x14003281a. PC D3D12 cannot set this flag
/// dynamically. A draw requiring it must wait for pixel shader translation.
unsafe extern "system" fn list_set_pixel_shader_depth_force_order(this: *mut c_void, force: i32) {
    // SAFETY: The method is called on a live wrapped command list.
    let mut recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    recording.force_pixel_depth_order = force != 0;
    if recording.force_pixel_depth_order {
        static REPORTED: std::sync::Once = std::sync::Once::new();
        REPORTED.call_once(|| eprintln!("D3D12: recorded Xbox pixel shader depth ordering"));
    }
}

/// Slot 126: the caller at 0x140032638 passes a rate and two combiners.
unsafe extern "system" fn list_set_shading_rate(
    this: *mut c_void,
    rate: D3D12_SHADING_RATE,
    combiners: *const [D3D12_SHADING_RATE_COMBINER; 2],
) {
    // SAFETY: This argument is null or points to the caller's two combiners.
    let combiners = unsafe { combiners.as_ref() }
        .copied()
        .unwrap_or(ShadingRate::FULL.combiners);
    let requested = ShadingRate { rate, combiners };
    // SAFETY: The wrapped command list is live and recording.
    let mut recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    let previous = recording.shading_rate.unwrap_or(ShadingRate::FULL);
    if requested == previous {
        return;
    }
    let mut device: Option<ID3D12Device> = None;
    // SAFETY: The list is live and the output is storage for its parent device.
    let _ = unsafe { recording.active.pc().GetDevice(&mut device) };
    let applied = if requested == ShadingRate::FULL
        || device.is_some_and(|device| requested.supported(&device))
    {
        requested
    } else {
        eprintln!("D3D12: unsupported shading rate {} with {combiners:?}; using 1x1", rate.0);
        ShadingRate::FULL
    };
    if applied != previous {
        match applied.apply(recording.active.pc()) {
            Ok(()) => recording.shading_rate = (applied != ShadingRate::FULL).then_some(applied),
            Err(error) => eprintln!("D3D12: could not set shading rate: {error}"),
        }
    }
}

/// Slot 32 binds the shader-visible CBV/SRV/UAV and sampler heaps.
/// The caller at 0x144e4cac2 supplies an array of two wrapped heaps.
unsafe extern "system" fn list_set_descriptor_heaps(
    this: *mut c_void,
    count: u32,
    heaps: *const *mut c_void,
) {
    if count > 2 || (count != 0 && heaps.is_null()) {
        eprintln!("D3D12: invalid SetDescriptorHeaps count or array");
        return;
    }
    let mut native = [None, None];
    for (index, heap) in native.iter_mut().take(count as usize).enumerate() {
        // SAFETY: Caller supplies count entries in the array.
        let wrapped = unsafe { heaps.add(index).read() };
        if wrapped.is_null() {
            eprintln!("D3D12: null shader-visible descriptor heap");
            return;
        }
        // SAFETY: Each element is a heap returned by the layer.
        *heap = Some(unsafe { descriptor_heap(wrapped) }.clone());
    }
    // SAFETY: The wrapped command list is live.
    let mut recording = lock(&unsafe { CommandListObject::get(this) }.value.recording);
    let heaps = &native[..count as usize];
    // SAFETY: The native heaps and command list remain live for the call.
    unsafe { recording.active.pc().SetDescriptorHeaps(heaps) };
    recording.heaps = heaps.to_vec();
}

/// Slot 52, ClearRenderTargetView at 0x1450a62d8.
unsafe extern "system" fn list_clear_render_target(
    this: *mut c_void, handle: usize, color: *const [f32; 4],
    count: u32, rects: *const windows::Win32::Foundation::RECT,
) {
    if color.is_null() || (count != 0 && rects.is_null()) {
        eprintln!("D3D12: invalid render target clear arguments");
        std::process::exit(1);
    }
    // SAFETY: The call uses a live list, native RTV handle, four floats,
    // and either zero rectangles or a count-sized rectangle array.
    unsafe {
        let list = &CommandListObject::get(this).value;
        let rects = (count != 0).then(|| std::slice::from_raw_parts(rects, count as usize));
        lock(&list.recording).active.pc().ClearRenderTargetView(
            D3D12_CPU_DESCRIPTOR_HANDLE { ptr: handle }, &*color, rects,
        );
    }
}

/// Slot 146, enhanced barrier groups at 0x14003210d. Each 16-byte group
/// names one contiguous array of global, texture or buffer barriers.
unsafe extern "system" fn list_barrier_groups(
    this: *mut c_void,
    count: u32,
    groups: *const windows::Win32::Graphics::Direct3D12::D3D12_BARRIER_GROUP,
) {
    use windows::Win32::Graphics::Direct3D12::*;
    if count == 0 {
        return;
    }
    if count > 4096 || !is_readable_cpu_range(groups as u64, count as usize * size_of::<D3D12_BARRIER_GROUP>()) {
        eprintln!("D3D12: invalid enhanced barrier group array");
        std::process::exit(1);
    }
    // SAFETY: Group array and its inputs are live for the duration of this call.
    let groups = unsafe { std::slice::from_raw_parts(groups, count as usize) };
    for group in groups {
        let Some((address, stride)) = (unsafe {
            match group.Type {
                D3D12_BARRIER_TYPE_GLOBAL => Some((group.Anonymous.pGlobalBarriers as u64, size_of::<D3D12_GLOBAL_BARRIER>())),
                D3D12_BARRIER_TYPE_TEXTURE => Some((group.Anonymous.pTextureBarriers as u64, size_of::<D3D12_TEXTURE_BARRIER>())),
                D3D12_BARRIER_TYPE_BUFFER => Some((group.Anonymous.pBufferBarriers as u64, size_of::<D3D12_BUFFER_BARRIER>())),
                _ => None,
            }
        }) else {
            eprintln!("D3D12: unknown enhanced barrier group type {:?}", group.Type);
            std::process::exit(1);
        };
        if group.NumBarriers > 4096 || (group.NumBarriers != 0
            && !is_readable_cpu_range(address, group.NumBarriers as usize * stride)) {
            eprintln!("D3D12: unreadable enhanced barrier payload");
            std::process::exit(1);
        }
    }
    // SAFETY: The wrapped command list is live.
    let list = &unsafe { CommandListObject::get(this) }.value;
    let recording = lock(&list.recording);
    match recording.active.pc().cast::<ID3D12GraphicsCommandList7>() {
        // SAFETY: The groups hold native resources returned by this device.
        Ok(pc) => unsafe { pc.Barrier(groups) },
        Err(error) => {
            eprintln!("D3D12: enhanced barriers are unavailable: {error}");
            std::process::exit(1);
        }
    }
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
            let value = CommandAllocator {
                pc: allocator,
                kind,
                memory_provider: Mutex::new(None),
            };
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
/// REFIID, void**). The allocator and any supplied PSO are layer objects.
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
    // SAFETY: Called on a Device object with one of our allocators and optional PSO.
    let (dev, allocator, pso) = unsafe {
        (
            device(this),
            &Object::<CommandAllocator>::get(allocator).value,
            (!state.is_null()).then(|| &Object::<PipelineState>::get(state).value.pc),
        )
    };
    let kind = D3D12_COMMAND_LIST_TYPE(kind);
    if allocator.kind != kind {
        return com::E_INVALIDARG;
    }
    let backend = SegmentBackend::deferred(&dev.pc, node_mask, kind, pso);
    // SAFETY: `out` is writable, and `iid` is null or points to a GUID.
    unsafe {
        *out = CommandList {
            recording: Mutex::new(ListRecording::new(backend, pso.cloned())),
            node_mask,
            va_mappings: Arc::clone(&dev.va_mappings),
        }
        .into_com(com::read_iid(iid));
    }
    com::S_OK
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
    let list = &unsafe { CommandListObject::get(this) }.value;
    let mut recording = lock(&list.recording);
    if recording.closed {
        return com::E_INVALIDARG;
    }
    let outcome = match recording.active.backend.recording.get() {
        // SAFETY: The active PC command list is live and recording.
        Some(Ok((pc, _))) => unsafe { pc.Close() },
        Some(Err(error)) => Err(error.clone()),
        // The title creates and closes empty lists during initialization.
        None => Ok(()),
    };
    recording.closed = outcome.is_ok();
    if let Err(error) = &outcome {
        let callers = crate::crash::callers(0, 3);
        eprintln!("D3D12: command list Close failed: {error} (from {})", callers.join(" <- "));
    }
    result(outcome)
}

fn fresh_command_list(
    device: &ID3D12Device,
    node: u32,
    kind: D3D12_COMMAND_LIST_TYPE,
    pso: Option<&ID3D12PipelineState>,
) -> windows::core::Result<(ID3D12GraphicsCommandList, ID3D12CommandAllocator)> {
    // SAFETY: Each recording has its own allocator. The caller retains
    // both until every native list from this recording is complete.
    unsafe {
        let allocator = device.CreateCommandAllocator::<ID3D12CommandAllocator>(kind)?;
        let list = device.CreateCommandList(node, kind, &allocator, pso)?;
        Ok((list, allocator))
    }
}

unsafe extern "system" fn list_reset(
    this: *mut c_void, allocator: *mut c_void, state: *mut c_void,
) -> i32 {
    if allocator.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Wrapped list, allocator and optional PSO are live.
    unsafe {
        let object = CommandListObject::get(this);
        let list = &object.value;
        let allocator = &Object::<CommandAllocator>::get(allocator).value;
        let pso = (!state.is_null()).then(|| &Object::<PipelineState>::get(state).value.pc);
        let mut recording = lock(&list.recording);
        let current = &recording.active.backend;
        if allocator.kind != current.kind {
            return com::E_INVALIDARG;
        }
        // The title can recycle an Xbox allocator while another wrapper is
        // still recording on it. A native allocator is exclusive to its list.
        let backend = SegmentBackend::deferred(&current.device, list.node_mask, allocator.kind, pso);
        *recording = ListRecording::new(backend, pso.cloned());
        // Reset requires exclusive recording access from the caller.
        object.prefix.get().write(XboxListFields::EMPTY);
        com::S_OK
    }
}

#[derive(Clone)]
enum CpuMarker {
    Value32 { address: usize, value: u32 },
    Timestamp { address: usize, _query: ID3D12QueryHeap, readback: ID3D12Resource },
}

impl CpuMarker {
    fn publish(&self) -> Result<(), String> {
        use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
        match self {
            Self::Value32 { address, value } if is_writable_marker(*address, 4) => {
                // SAFETY: The naturally aligned guest slot is writable through submit.
                unsafe { AtomicU32::from_ptr(*address as *mut u32) }.store(*value, Ordering::Release);
                Ok(())
            }
            Self::Timestamp { address, readback, .. } if is_writable_marker(*address, 8) => {
                let mut mapped = ptr::null_mut();
                let read = windows::Win32::Graphics::Direct3D12::D3D12_RANGE { Begin: 0, End: 8 };
                // SAFETY: The fence completed the write to this 8-byte readback buffer.
                unsafe { readback.Map(0, Some(&read), Some(&mut mapped)) }
                    .map_err(|error| error.to_string())?;
                if mapped.is_null() {
                    return Err("timestamp readback map returned null".into());
                }
                // SAFETY: Map returned one readable u64 and the guest slot is writable.
                unsafe {
                    let timestamp = mapped.cast::<u64>().read_unaligned();
                    readback.Unmap(0, Some(&windows::Win32::Graphics::Direct3D12::D3D12_RANGE::default()));
                    AtomicU64::from_ptr(*address as *mut u64).store(timestamp, Ordering::Release);
                }
                Ok(())
            }
            _ => Err("CPU marker destination is no longer writable".into()),
        }
    }
}

fn is_writable_marker(address: usize, size: usize) -> bool {
    use windows::Win32::System::Memory::{
        VirtualQuery, MEMORY_BASIC_INFORMATION, MEM_COMMIT, PAGE_READWRITE,
    };
    if address == 0 || !address.is_multiple_of(size) {
        return false;
    }
    let mut region = MEMORY_BASIC_INFORMATION::default();
    // SAFETY: VirtualQuery inspects the address without dereferencing it.
    let bytes = unsafe { VirtualQuery(Some(address as *const c_void), &mut region, size_of::<MEMORY_BASIC_INFORMATION>()) };
    bytes != 0 && region.State == MEM_COMMIT && region.Protect == PAGE_READWRITE
        && address.saturating_add(size) <= (region.BaseAddress as usize).saturating_add(region.RegionSize)
}

/// Slot 71, Write32BitValueBottomOfPipeX. The observed destination at
/// 0x144ed46a3 is a DWORD in the CPU profiler's three-frame buffer.
unsafe extern "system" fn list_write_cpu_marker(
    this: *mut c_void, address: usize, value: u32, mode: u32, flags: u32,
) {
    if mode != 0 || flags != 0 || !is_writable_marker(address, 4) {
        eprintln!("D3D12: unsupported slot 71 marker destination or mode");
        std::process::exit(1);
    }
    // SAFETY: The game passes a live wrapped command list.
    lock(&unsafe { CommandListObject::get(this) }.value.recording)
        .active.markers.push(CpuMarker::Value32 { address, value });
}

/// Slot 72, the 64-bit timing marker. The GPU timestamp form is observed
/// at 0x142482b31 with zero value and flush arguments and flag 1.
unsafe extern "system" fn list_write_timestamp(
    this: *mut c_void, address: usize, value: u64, flush: u32, flags: u32,
) {
    if value != 0 || flush != 0 || flags != 1 || !is_writable_marker(address, 8) {
        eprintln!("D3D12: unsupported slot 72 timestamp destination or mode");
        std::process::exit(1);
    }
    // SAFETY: The game passes a live wrapped command list.
    let list = &unsafe { CommandListObject::get(this) }.value;
    if let Err(error) = record_timestamp(list, address) {
        eprintln!("D3D12: could not record GPU timestamp: {error}");
        std::process::exit(1);
    }
}

fn record_timestamp(list: &CommandList, address: usize) -> windows::core::Result<()> {
    use windows::Win32::Graphics::Direct3D12::*;
    // SAFETY: All COM objects and descriptions are valid. The command list is
    // recording, and the marker retains the query and readback until reset.
    let mut recording = lock(&list.recording);
    let active = &mut recording.active;
    unsafe {
        let mut pc: Option<ID3D12Device> = None;
        active.pc().GetDevice(&mut pc)?;
        let pc = pc.ok_or_else(|| windows::core::Error::from_hresult(windows::core::HRESULT(com::E_POINTER)))?;
        let kind = if active.pc().GetType() == D3D12_COMMAND_LIST_TYPE_COPY {
            D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP
        } else {
            D3D12_QUERY_HEAP_TYPE_TIMESTAMP
        };
        let mut query = None;
        pc.CreateQueryHeap(&D3D12_QUERY_HEAP_DESC {
            Type: kind, Count: 1, NodeMask: 0,
        }, &mut query)?;
        let query: ID3D12QueryHeap = query.ok_or_else(|| windows::core::Error::from_hresult(windows::core::HRESULT(com::E_POINTER)))?;
        let mut readback: Option<ID3D12Resource> = None;
        pc.CreateCommittedResource(
            &D3D12_HEAP_PROPERTIES {
                Type: D3D12_HEAP_TYPE_READBACK,
                CreationNodeMask: 1,
                VisibleNodeMask: 1,
                ..Default::default()
            },
            D3D12_HEAP_FLAG_NONE,
            &D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                Width: 8,
                Height: 1,
                DepthOrArraySize: 1,
                MipLevels: 1,
                SampleDesc: windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                ..Default::default()
            },
            D3D12_RESOURCE_STATE_COPY_DEST,
            None,
            &mut readback,
        )?;
        let readback = readback.ok_or_else(|| windows::core::Error::from_hresult(windows::core::HRESULT(com::E_POINTER)))?;
        active.pc().EndQuery(&query, D3D12_QUERY_TYPE_TIMESTAMP, 0);
        active.pc().ResolveQueryData(&query, D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, &readback, 0);
        active.markers.push(CpuMarker::Timestamp { address, _query: query, readback });
    }
    Ok(())
}

/// Slot 74 at 0x142484b0c. The observed comparison, 7, waits for an
/// unsigned value at least as large as the reference. Split the list so
/// this wait does not prevent commands recorded before it from executing.
unsafe extern "system" fn list_wait_for_value(
    this: *mut c_void, address: usize, comparison: u32, reference: u64, flags: u32,
) {
    if comparison != 7 || flags != 1 || !is_writable_marker(address, 8) {
        eprintln!("D3D12: unsupported slot 74 wait address, comparison or flags");
        std::process::exit(1);
    }
    // SAFETY: Called on a live recording command list.
    let list = &unsafe { CommandListObject::get(this) }.value;
    if let Err(error) = split_at_wait(list, ValueWait { address, reference }) {
        eprintln!("D3D12: could not split command list at memory wait: {error}");
        std::process::exit(1);
    }
}

fn split_at_wait(list: &CommandList, wait: ValueWait) -> windows::core::Result<()> {
    let mut recording = lock(&list.recording);
    // SAFETY: We own the list state under the lock. After the old list is
    // closed, the same allocator can record a new list. Reapply the state
    // currently exposed by this layer, the initial PSO and bound heaps.
    unsafe {
        let backend = &recording.active.backend;
        let (old, allocator) = backend.start()?;
        let pc = &backend.device;
        let kind = backend.kind;
        let stage = |label: &str, error: windows::core::Error|
            windows::core::Error::new(error.code(), format!("{label}: {error}"));
        old.Close().map_err(|error| stage("closing segment", error))?;
        let next: ID3D12GraphicsCommandList = pc.CreateCommandList(
            list.node_mask, kind, allocator, recording.initial_pso.as_ref(),
        ).map_err(|error| stage("creating continuation", error))?;
        if !recording.heaps.is_empty() {
            next.SetDescriptorHeaps(&recording.heaps);
        }
        if let Some(topology) = recording.topology {
            next.IASetPrimitiveTopology(topology);
        }
        if !recording.viewports.is_empty() {
            next.RSSetViewports(&recording.viewports);
        }
        if !recording.scissors.is_empty() {
            next.RSSetScissorRects(&recording.scissors);
        }
        if let Some(factor) = &recording.blend_factor {
            next.OMSetBlendFactor(Some(factor));
        }
        if recording.stencil_ref != 0 {
            next.OMSetStencilRef(recording.stencil_ref);
        }
        if let Some(bounds) = recording.depth_bounds {
            bounds.apply(&next);
        }
        if let Some(view) = &recording.index_view {
            next.IASetIndexBuffer(Some(view));
        }
        if recording.render_targets.color_count != 0 || recording.render_targets.depth_bound {
            recording.render_targets.apply(&next);
        }
        if let Some(root) = &recording.graphics_root {
            next.SetGraphicsRootSignature(root);
            for view in &recording.root_views {
                view.apply(&next);
            }
        }
        if let Some(shading_rate) = recording.shading_rate {
            shading_rate.apply(&next).map_err(|error| stage("restoring shading rate", error))?;
        }
        let continuation = SegmentBackend::deferred(pc, list.node_mask, kind, recording.initial_pso.as_ref());
        let _ = continuation.recording.set(Ok((next, allocator.clone())));
        let prior = std::mem::replace(&mut recording.active, ListSegment {
            backend: Arc::new(continuation), markers: Vec::new(), wait: Some(wait),
        });
        recording.previous.push(prior);
    }
    Ok(())
}

/// Slot 139 reopens a list with the allocator selected at 0x142474c77.
/// Only the null initial state and zero flags are observed at 0x142474cce.
unsafe extern "system" fn list_reset_x(
    this: *mut c_void,
    allocator: *mut c_void,
    initial_state: *mut c_void,
    flags: u64,
) -> i32 {
    if !initial_state.is_null() || flags != 0 {
        return com::E_INVALIDARG;
    }
    // SAFETY: Same object contract as the ordinary reset entry point.
    unsafe { list_reset(this, allocator, ptr::null_mut()) }
}

// ---- Descriptor heaps -------------------------------------------------------

/// The game's descriptor heap: a PC descriptor heap underneath.
pub struct DescriptorHeap {
    pub pc: ID3D12DescriptorHeap,
}

/// Slots in the Xbox descriptor heap vtable; unknown ones are named traps.
const DESCRIPTOR_HEAP_SLOTS: usize = 16;

/// Heap slots 9 and 10 match PC `ID3D12DescriptorHeap` numbering:
/// `GetCPUDescriptorHandleForHeapStart` and `GetGPUDescriptorHandleForHeapStart`,
/// called at sites `0x141cf3358` and `0x141cf3392` with `rcx = heap` and the
/// 8-byte handle returned directly in `rax`.
fn descriptor_heap_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<DescriptorHeap>(
            "ID3D12DescriptorHeapX",
            DESCRIPTOR_HEAP_SLOTS,
            &[
                (9, heap_cpu_handle_start as *const () as usize),
                (10, heap_gpu_handle_start as *const () as usize),
            ],
        )
    })
}

/// # Safety
/// `this` must be a DescriptorHeap object.
unsafe fn descriptor_heap<'a>(this: *mut c_void) -> &'a ID3D12DescriptorHeap {
    // SAFETY: The caller's contract.
    &unsafe { Object::<DescriptorHeap>::get(this) }.value.pc
}

/// Slot 14, `CreateDescriptorHeap(D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)`
/// (site `0x141cf32fa`, IID `8efb471d-616c-4f49-90f7-127bb763fa51`).
unsafe extern "system" fn create_descriptor_heap(
    this: *mut c_void,
    desc: *const D3D12_DESCRIPTOR_HEAP_DESC,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if desc.is_null() || out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Called on a Device object with a caller-provided descriptor.
    let pc = &unsafe { device(this) }.pc;
    // SAFETY: `desc` points to a 16-byte D3D12_DESCRIPTOR_HEAP_DESC.
    match unsafe { pc.CreateDescriptorHeap::<ID3D12DescriptorHeap>(&*desc) } {
        Ok(heap) => {
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    descriptor_heap_vtable(),
                    "ID3D12DescriptorHeapX",
                    com::read_iid(iid),
                    DescriptorHeap { pc: heap },
                )
            };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

unsafe extern "system" fn heap_cpu_handle_start(this: *mut c_void) -> usize {
    // SAFETY: Called on a DescriptorHeap object.
    unsafe { descriptor_heap(this).GetCPUDescriptorHandleForHeapStart().ptr }
}

unsafe extern "system" fn heap_gpu_handle_start(this: *mut c_void) -> u64 {
    // SAFETY: Called on a DescriptorHeap object.
    unsafe { descriptor_heap(this).GetGPUDescriptorHandleForHeapStart().ptr }
}

/// Slot 16, `CreateRootSignature(UINT nodeMask, const void* blob,
/// SIZE_T blobLength, REFIID, void**)` (site `0x140fa0b34`).
unsafe extern "system" fn create_root_signature(
    this: *mut c_void,
    node_mask: u32,
    blob: *const c_void,
    blob_len: usize,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable COM output slot.
    unsafe { out.write(ptr::null_mut()) };
    if blob.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: `iid` is readable for 16 bytes.
    if unsafe { iid.read() } != ID3D12RootSignature::IID {
        return com::E_NOINTERFACE;
    }
    // SAFETY: `blob` points to `blob_len` readable bytes from root signature serialization.
    let bytes = unsafe { std::slice::from_raw_parts(blob.cast::<u8>(), blob_len) };
    // SAFETY: Called on a Device object with a serialized root signature blob.
    let pc = &unsafe { device(this) }.pc;
    let pre = unsafe { pc.GetDeviceRemovedReason() };
    if let Err(err) = pre {
        static LOGGED: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
        if !LOGGED.swap(true, std::sync::atomic::Ordering::Relaxed) {
            eprintln!("D3D12: device ALREADY removed before CreateRootSignature: {err}");
        }
    }
    match unsafe { pc.CreateRootSignature::<ID3D12RootSignature>(node_mask, bytes) } {
        Ok(sig) => {
            check_health(pc, "create_root_signature ok");
            record_root_parameters(&sig, bytes);
            // SAFETY: Transfer one COM reference to `out`.
            unsafe { out.write(sig.into_raw()) };
            com::S_OK
        }
        Err(err) => {
            let reason = unsafe { pc.GetDeviceRemovedReason() };
            static CNT: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);
            if CNT.fetch_add(1, std::sync::atomic::Ordering::Relaxed) < 5 {
                eprintln!("D3D12: CreateRootSignature failed (node_mask={node_mask:#x}, len={blob_len:#x}): {err} (removed={reason:?})");
            }
            err.code().0
        }
    }
}

fn is_readable_cpu_range(addr: u64, len: usize) -> bool {
    use windows::Win32::System::Memory::{
        VirtualQuery, MEMORY_BASIC_INFORMATION, MEM_COMMIT, PAGE_GUARD, PAGE_NOACCESS,
    };
    if addr == 0 || len == 0 {
        return false;
    }
    let mut mbi = MEMORY_BASIC_INFORMATION::default();
    // SAFETY: Querying process virtual address range at `addr`.
    let queried = unsafe {
        VirtualQuery(
            Some(addr as *const c_void),
            &mut mbi,
            std::mem::size_of::<MEMORY_BASIC_INFORMATION>(),
        )
    };
    if queried == 0 || mbi.State != MEM_COMMIT {
        return false;
    }
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)).0 != 0 {
        return false;
    }
    let region_end = (mbi.BaseAddress as usize).saturating_add(mbi.RegionSize);
    (addr as usize).saturating_add(len) <= region_end
}

/// PC D3D12 requires CBV addresses at D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT.
const CBV_ALIGNMENT: u64 = 256;

enum CbvTranslation {
    View(u64, u32),
    Unbacked,
    /// The title's address maps into shared memory at an offset PC D3D12 cannot view.
    Unaligned(u64),
}

/// Title CBVs may start at 16-byte offsets (0x2118cd6ff20 from slot 17 at
/// 0x14247927a). PC drivers remove the device on an unaligned CBV, and a
/// snapshot copy would freeze memory the title keeps writing, so such views
/// are reported and left null until shaders read them through raw buffers.
fn translate_or_upload_cbv(dev: &Device, loc: u64, size: u32) -> CbvTranslation {
    if loc == 0 {
        return CbvTranslation::View(0, 0);
    }
    let aligned = (size.max(1) + 255) & !255;
    {
        let map = lock(&dev.va_mappings);
        for m in map.iter() {
            if let Some(gpu_va) = m.translate(loc, u64::from(aligned)) {
                return if gpu_va.is_multiple_of(CBV_ALIGNMENT) {
                    CbvTranslation::View(gpu_va, aligned)
                } else {
                    CbvTranslation::Unaligned(gpu_va)
                };
            }
        }
    }
    if !is_readable_cpu_range(loc, size as usize) {
        return CbvTranslation::Unbacked;
    }
    upload_cbv(dev, loc, size, aligned).map_or(CbvTranslation::Unbacked, |gpu_va| CbvTranslation::View(gpu_va, aligned))
}

fn upload_cbv(dev: &Device, loc: u64, size: u32, aligned: u32) -> Option<u64> {
    let heap = D3D12_HEAP_PROPERTIES {
        Type: D3D12_HEAP_TYPE_UPLOAD,
        ..Default::default()
    };
    let desc = D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Alignment: 0,
        Width: aligned as u64,
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        Format: windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT(0),
        SampleDesc: windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC {
            Count: 1,
            Quality: 0,
        },
        Layout: windows::Win32::Graphics::Direct3D12::D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        Flags: windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_FLAG_NONE,
    };
    let mut resource: Option<ID3D12Resource> = None;
    // SAFETY: Creating a small UPLOAD buffer on a live PC device.
    unsafe {
        dev.pc.CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAGS(0),
            &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ,
            None,
            &mut resource,
        )
    }
    .ok()?;
    let resource = resource?;
    let mut mapped: *mut c_void = ptr::null_mut();
    // SAFETY: Mapping the entire UPLOAD buffer to copy `size` bytes from `loc`.
    if unsafe { resource.Map(0, None, Some(&mut mapped)) }.is_ok() && !mapped.is_null() {
        // SAFETY: `is_readable_cpu_range` verified `loc..loc+size` is committed and readable.
        unsafe {
            ptr::write_bytes(mapped.cast::<u8>(), 0, aligned as usize);
            ptr::copy_nonoverlapping(loc as *const u8, mapped.cast::<u8>(), size as usize);
            resource.Unmap(0, None);
        }
    }
    // SAFETY: `resource` is a valid buffer.
    let gpu_va = unsafe { resource.GetGPUVirtualAddress() };
    lock(&dev.va_mappings).push(GpuVaMapping {
        xbox_va: loc,
        size: aligned as u64,
        gpu_va,
        resource,
    });
    Some(gpu_va)
}

/// Slot 17, `CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC*,
/// D3D12_CPU_DESCRIPTOR_HANDLE)` (site `0x14247927a`).
unsafe extern "system" fn create_constant_buffer_view(
    this: *mut c_void,
    desc: *const D3D12_CONSTANT_BUFFER_VIEW_DESC,
    dest_descriptor: usize,
) {
    let dev = unsafe { device(this) };
    let translated = if desc.is_null() {
        None
    } else {
        // SAFETY: Caller passes a readable D3D12_CONSTANT_BUFFER_VIEW_DESC.
        let d = unsafe { desc.read() };
        match translate_or_upload_cbv(dev, d.BufferLocation, d.SizeInBytes) {
            CbvTranslation::View(gpu_va, size) => Some(D3D12_CONSTANT_BUFFER_VIEW_DESC {
                BufferLocation: gpu_va,
                SizeInBytes: size,
            }),
            CbvTranslation::Unaligned(gpu_va) => {
                static COUNT: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
                let count = COUNT.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                if count < 8 || count.is_power_of_two() {
                    eprintln!(
                        "D3D12: CBV at Xbox VA {:#x} ({:#x} bytes) maps to unaligned GPU VA {gpu_va:#x} -> null CBV (#{})",
                        d.BufferLocation, d.SizeInBytes, count + 1
                    );
                }
                None
            }
            CbvTranslation::Unbacked => {
                eprintln!(
                    "D3D12: CBV at unbacked Xbox VA {:#x} ({:#x} bytes) -> null CBV",
                    d.BufferLocation, d.SizeInBytes
                );
                None
            }
        }
    };
    let desc_ptr = translated.as_ref().map_or(ptr::null(), ptr::from_ref);
    // SAFETY: Called on a Device object with a valid CPU descriptor handle and PC GPU VA.
    unsafe {
        dev.pc.CreateConstantBufferView(
            (!desc_ptr.is_null()).then_some(desc_ptr),
            D3D12_CPU_DESCRIPTOR_HANDLE {
                ptr: dest_descriptor,
            },
        );
    }
    check_health(&dev.pc, "create_constant_buffer_view");
}

fn view_first_element(
    offset: u64, width: u64,
    first: u64,
    count: u32,
    stride: u32,
    format: i32,
) -> Option<u64> {
    let bytes = if stride != 0 && format == 0 {
        u64::from(stride)
    } else if stride == 0 && matches!(format, 1..=45 | 48..=65) {
        u64::from(dxgi_format_block(format as u32).1)
    } else {
        return None;
    };
    let end = first.checked_add(u64::from(count))?.checked_mul(bytes)?;
    if end > width || !offset.is_multiple_of(bytes) {
        return None;
    }
    first.checked_add(offset / bytes)
}

/// Slot 18, `CreateShaderResourceView(ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
/// D3D12_CPU_DESCRIPTOR_HANDLE)` (site `0x140164efb`).
unsafe extern "system" fn create_shader_resource_view(
    this: *mut c_void,
    resource: *mut c_void,
    desc: *const D3D12_SHADER_RESOURCE_VIEW_DESC,
    dest_descriptor: usize,
) {
    // SAFETY: Caller passes null, a native resource or a layer slice.
    let slice = unsafe { buffer_slice(resource) };
    let mut adjusted;
    let (res, desc) = if let Some(slice) = slice {
        if desc.is_null() {
            eprintln!("D3D12: a buffer slice SRV requires an explicit description");
            std::process::exit(1);
        }
        // SAFETY: The caller provides one readable SRV descriptor.
        adjusted = unsafe { desc.read() };
        if adjusted.ViewDimension != D3D12_SRV_DIMENSION_BUFFER {
            eprintln!("D3D12: non-buffer SRV for a buffer slice");
            std::process::exit(1);
        }
        // SAFETY: The view dimension selects the buffer union field.
        let mut buffer = unsafe { adjusted.Anonymous.Buffer };
        let Some(first) = view_first_element(
            slice.offset, slice.desc.Width, buffer.FirstElement, buffer.NumElements, buffer.StructureByteStride, adjusted.Format.0,
        ) else {
            eprintln!("D3D12: slice SRV does not fit its aligned parent buffer");
            std::process::exit(1);
        };
        buffer.FirstElement = first;
        adjusted.Anonymous.Buffer = buffer;
        (Some(&slice.parent), Some(ptr::from_ref(&adjusted)))
    } else {
        // SAFETY: The slice case was handled above.
        (unsafe { ID3D12Resource::from_raw_borrowed(&resource) }, (!desc.is_null()).then_some(desc))
    };
    // SAFETY: Called on a Device object with a valid CPU descriptor handle.
    let pc = &unsafe { device(this) }.pc;
    unsafe {
        pc.CreateShaderResourceView(
            res,
            desc,
            D3D12_CPU_DESCRIPTOR_HANDLE {
                ptr: dest_descriptor,
            },
        );
    }
    check_health(pc, "create_shader_resource_view");
}

/// Slot 19, `CreateUnorderedAccessView(ID3D12Resource*, ID3D12Resource*,
/// const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE)`
/// (site `0x141647610`).
unsafe extern "system" fn create_unordered_access_view(
    this: *mut c_void,
    resource: *mut c_void,
    counter_resource: *mut c_void,
    desc: *const D3D12_UNORDERED_ACCESS_VIEW_DESC,
    dest_descriptor: usize,
) {
    use windows::Win32::Graphics::Direct3D12::D3D12_UAV_DIMENSION_BUFFER;
    // SAFETY: Each argument is null or a live layer/native resource.
    let (slice, counter_slice) = unsafe { (buffer_slice(resource), buffer_slice(counter_resource)) };
    let mut adjusted;
    let (res, desc) = if let Some(slice) = slice {
        if desc.is_null() || counter_slice.is_some() {
            eprintln!("D3D12: buffer slice UAV needs a description and a native counter");
            std::process::exit(1);
        }
        // SAFETY: Caller supplies a readable descriptor.
        adjusted = unsafe { desc.read() };
        if adjusted.ViewDimension != D3D12_UAV_DIMENSION_BUFFER {
            eprintln!("D3D12: non-buffer UAV for a buffer slice");
            std::process::exit(1);
        }
        // SAFETY: The view dimension selects the buffer union field.
        let mut buffer = unsafe { adjusted.Anonymous.Buffer };
        let Some(first) = view_first_element(
            slice.offset, slice.desc.Width, buffer.FirstElement, buffer.NumElements, buffer.StructureByteStride, adjusted.Format.0,
        ) else {
            eprintln!("D3D12: slice UAV does not fit its aligned parent buffer");
            std::process::exit(1);
        };
        buffer.FirstElement = first;
        adjusted.Anonymous.Buffer = buffer;
        (Some(&slice.parent), Some(ptr::from_ref(&adjusted)))
    } else {
        // SAFETY: The slice case was handled above.
        (unsafe { ID3D12Resource::from_raw_borrowed(&resource) }, (!desc.is_null()).then_some(desc))
    };
    if counter_slice.is_some() {
        eprintln!("D3D12: unaligned UAV counter resources are unsupported");
        std::process::exit(1);
    }
    // SAFETY: A non-null counter is a native resource.
    let counter = unsafe { ID3D12Resource::from_raw_borrowed(&counter_resource) };
    // SAFETY: Called on a Device object with a valid CPU descriptor handle.
    let pc = &unsafe { device(this) }.pc;
    unsafe {
        pc.CreateUnorderedAccessView(
            res,
            counter,
            desc,
            D3D12_CPU_DESCRIPTOR_HANDLE {
                ptr: dest_descriptor,
            },
        );
    }
    check_health(pc, "create_unordered_access_view");
}

/// Slot 20, `CreateRenderTargetView(ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
/// D3D12_CPU_DESCRIPTOR_HANDLE)` (site `0x140cc29e4`).
unsafe extern "system" fn create_render_target_view(
    this: *mut c_void,
    resource: *mut c_void,
    desc: *const D3D12_RENDER_TARGET_VIEW_DESC,
    dest_descriptor: usize,
) {
    // SAFETY: `resource` is null or a PC `ID3D12Resource`.
    let res = unsafe { ID3D12Resource::from_raw_borrowed(&resource) };
    let desc = if desc.is_null() { None } else { Some(desc) };
    // SAFETY: Called on a Device object with a valid CPU descriptor handle.
    let pc = &unsafe { device(this) }.pc;
    unsafe {
        pc.CreateRenderTargetView(
            res,
            desc,
            D3D12_CPU_DESCRIPTOR_HANDLE {
                ptr: dest_descriptor,
            },
        );
    }
    check_health(pc, "create_render_target_view");
}

/// Slot 21, `CreateDepthStencilView(ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*,
/// D3D12_CPU_DESCRIPTOR_HANDLE)` (site `0x1414a69e2`).
unsafe extern "system" fn create_depth_stencil_view(
    this: *mut c_void,
    resource: *mut c_void,
    desc: *const D3D12_DEPTH_STENCIL_VIEW_DESC,
    dest_descriptor: usize,
) {
    // SAFETY: `resource` is null or a PC `ID3D12Resource`.
    let res = unsafe { ID3D12Resource::from_raw_borrowed(&resource) };
    let desc = if desc.is_null() { None } else { Some(desc) };
    // SAFETY: Called on a Device object with a valid CPU descriptor handle.
    unsafe {
        device(this).pc.CreateDepthStencilView(
            res,
            desc,
            D3D12_CPU_DESCRIPTOR_HANDLE {
                ptr: dest_descriptor,
            },
        );
    }
}

/// Slot 24, `CopyDescriptorsSimple(UINT numDescriptors,
/// D3D12_CPU_DESCRIPTOR_HANDLE destStart, D3D12_CPU_DESCRIPTOR_HANDLE srcStart,
/// D3D12_DESCRIPTOR_HEAP_TYPE)` (site `0x144ecc87e`).
unsafe extern "system" fn copy_descriptors_simple(
    this: *mut c_void,
    num_descriptors: u32,
    dest_start: usize,
    src_start: usize,
    heap_type: i32,
) {
    // SAFETY: Called on a Device object with valid CPU descriptor handles.
    let pc = &unsafe { device(this) }.pc;
    unsafe {
        pc.CopyDescriptorsSimple(
            num_descriptors,
            D3D12_CPU_DESCRIPTOR_HANDLE { ptr: dest_start },
            D3D12_CPU_DESCRIPTOR_HANDLE { ptr: src_start },
            D3D12_DESCRIPTOR_HEAP_TYPE(heap_type),
        );
    }
    check_health(pc, "copy_descriptors_simple");
}

/// Slot 70, `CreateShaderResourceViewX(const D3D12_RESOURCE_DESC*,
/// const D3D12XBOX_PLACED_SRV_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE)`
/// (site `0x144ecc81b`). The placed SRV description starts with a 40-byte
/// `D3D12_SHADER_RESOURCE_VIEW_DESC` followed by the 8-byte GPU virtual address
/// at `+0x28` (site `0x145bdba63`).
unsafe extern "system" fn create_shader_resource_view_x(
    this: *mut c_void,
    resource_desc: *const D3D12_RESOURCE_DESC,
    desc: *const u8,
    dest_descriptor: usize,
) {
    if resource_desc.is_null() || desc.is_null() {
        return;
    }
    // SAFETY: `resource_desc` and `desc` (+0x28 GPU VA) are caller-provided.
    let (mut res_desc, mut srv_desc, gpu_va) = unsafe {
        (
            resource_desc.read(),
            desc.cast::<D3D12_SHADER_RESOURCE_VIEW_DESC>().read(),
            desc.add(0x28).cast::<u64>().read(),
        )
    };
    sanitize_resource_desc(&mut res_desc);
    let dest = D3D12_CPU_DESCRIPTOR_HANDLE {
        ptr: dest_descriptor,
    };
    let dev = unsafe { device(this) };
    let pc = &dev.pc;
    let adjusted = if gpu_va != 0 && res_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
        && srv_desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER
    {
        let page_offset = gpu_va & 0xffff;
        // SAFETY: The view dimension selects the buffer field.
        let mut view = unsafe { srv_desc.Anonymous.Buffer };
        view_first_element(page_offset, res_desc.Width, view.FirstElement, view.NumElements,
            view.StructureByteStride, srv_desc.Format.0)
            .zip(page_offset.checked_add(res_desc.Width).and_then(|end| end.checked_next_multiple_of(0x10000)))
            .map(|(first, width)| {
                res_desc.Width = width;
                view.FirstElement = first;
                (view, shared_buffer_parent(dev, gpu_va - page_offset, res_desc))
            })
    } else {
        None
    };
    match adjusted {
        Some((view, Ok((resource, _)))) => {
            srv_desc.Anonymous.Buffer = view;
            // SAFETY: The parent is retained by the device through descriptor use.
            unsafe { pc.CreateShaderResourceView(Some(&resource), Some(&srv_desc), dest) };
        }
        other => {
            if gpu_va != 0 {
                static LOGGED: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);
                if LOGGED.fetch_add(1, std::sync::atomic::Ordering::Relaxed) < 8 {
                    let reason = match other {
                        Some((_, Err(error))) => error.to_string(),
                        _ => "no compatible shared buffer view".into(),
                    };
                    eprintln!("D3D12: slot 70 null SRV at Xbox VA {gpu_va:#x}: {reason}");
                }
            }
            // SAFETY: Null descriptor for a resource we cannot bind.
            unsafe { pc.CreateShaderResourceView(None, Some(&srv_desc), dest) };
        }
    }
    check_health(pc, "slot 70 SRV");
}

fn barrier_layout_to_state(layout: u32) -> D3D12_RESOURCE_STATES {
    match layout {
        u32::MAX | 0 | 0x10 | 0x18 => D3D12_RESOURCE_STATE_COMMON,
        1 | 0x11 | 0x19 => D3D12_RESOURCE_STATE_GENERIC_READ,
        2 => D3D12_RESOURCE_STATE_RENDER_TARGET,
        3 | 0x12 | 0x1a => D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        4 => D3D12_RESOURCE_STATE_DEPTH_WRITE,
        5 => D3D12_RESOURCE_STATE_DEPTH_READ,
        6 | 0x13 | 0x1b => {
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
        }
        7 | 0x14 | 0x1c => D3D12_RESOURCE_STATE_COPY_SOURCE,
        8 | 0x15 | 0x1d => D3D12_RESOURCE_STATE_COPY_DEST,
        9 => D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
        10 => D3D12_RESOURCE_STATE_RESOLVE_DEST,
        _ => D3D12_RESOURCE_STATE_COMMON,
    }
}

#[expect(clippy::too_many_arguments, reason = "forwards D3D12 CreateCommittedResource parameters")]
unsafe fn committed_resource(
    this: *mut c_void,
    heap_props: *const D3D12_HEAP_PROPERTIES,
    heap_flags: i32,
    desc: *const D3D12_RESOURCE_DESC,
    state: D3D12_RESOURCE_STATES,
    clear: *const D3D12_CLEAR_VALUE,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable COM output slot.
    unsafe { out.write(ptr::null_mut()) };
    if heap_props.is_null() || desc.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Inputs are readable for their ABI-defined sizes.
    let (heap_props, mut desc, iid) = unsafe { (heap_props.read(), desc.read(), iid.read()) };
    if iid != ID3D12Resource::IID {
        return com::E_NOINTERFACE;
    }
    sanitize_resource_desc(&mut desc);
    let clear = if clear.is_null() { None } else { Some(clear) };
    // PC rejects HEAP_FLAG_ALLOW_DISPLAY (0x8) on committed resources without
    // swapchain/display backing; strip it and any Xbox-only high heap bits.
    let flags = D3D12_HEAP_FLAGS(heap_flags & !0x8 & 0xffff);
    // SAFETY: `this` is a live Device object.
    let pc = &unsafe { device(this) }.pc;
    let mut resource: Option<ID3D12Resource> = None;
    // SAFETY: Validated descriptors and output pointer on a live PC device.
    let outcome = unsafe {
        pc.CreateCommittedResource(&heap_props, flags, &desc, state, clear, &mut resource)
    };
    check_health(pc, "committed_resource");
    match outcome {
        Ok(()) => {
            let Some(resource) = resource else {
                return com::E_POINTER;
            };
            // SAFETY: Transfer one COM reference to `out`.
            unsafe { out.write(resource.into_raw()) };
            com::S_OK
        }
        Err(err) => {
            eprintln!(
                "D3D12: CreateCommittedResource failed (heap {:?}, flags {heap_flags:#x}, desc {:?}, clear {}, state {:#x}): {err}",
                heap_props.Type, desc, clear.is_some(), state.0
            );
            err.code().0
        }
    }
}

/// Slot 27, `CreateCommittedResource` (site `0x142481bce`).
unsafe extern "system" fn create_committed_resource(
    this: *mut c_void,
    heap_props: *const D3D12_HEAP_PROPERTIES,
    heap_flags: i32,
    desc: *const D3D12_RESOURCE_DESC,
    initial_state: u32,
    clear: *const D3D12_CLEAR_VALUE,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    let state = if initial_state == u32::MAX {
        D3D12_RESOURCE_STATE_COMMON
    } else {
        D3D12_RESOURCE_STATES(initial_state as i32)
    };
    // SAFETY: Same ABI validation inside `committed_resource`.
    unsafe { committed_resource(this, heap_props, heap_flags, desc, state, clear, iid, out) }
}

/// Slot 127, Xbox `CreateCommittedResource3`-shaped call (site `0x14193e1b4`):
/// `(heapProps, heapFlags, desc, initialLayout, clearValue, protectedSession,
/// numCastableFormats, castableFormats, riid, out)`.
unsafe extern "system" fn create_committed_resource_x(
    this: *mut c_void,
    heap_props: *const D3D12_HEAP_PROPERTIES,
    heap_flags: i32,
    desc: *const D3D12_RESOURCE_DESC,
    initial_layout: u32,
    clear: *const D3D12_CLEAR_VALUE,
    _protected_session: *mut c_void,
    _num_castable_formats: u32,
    _castable_formats: *const c_void,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    let state = barrier_layout_to_state(initial_layout);
    // SAFETY: Same ABI validation inside `committed_resource`.
    unsafe { committed_resource(this, heap_props, heap_flags, desc, state, clear, iid, out) }
}

/// Slot 74 (site `0x141e6c2bb`): `(va, page_count, out_gpu_va)` called right
/// after `XMemVirtualAlloc` + `XMemMapPhysicalPages` to register/lock a GPU VA
/// range for the physical memory pool. On PC our Xbox VAs match CPU VAs
/// directly; verify `va` is non-null, write `*out = va`, and return `S_OK`.
// FILL: confirm exact GDK method name and whether `*out` is GPU VA or handle.
unsafe extern "system" fn register_virtual_memory_x(
    _this: *mut c_void,
    va: u64,
    page_count: u32,
    out: *mut u64,
) -> i32 {
    if va == 0 || page_count == 0 {
        return com::E_INVALIDARG;
    }
    if !out.is_null() {
        // SAFETY: Caller provides an 8-byte output slot at `out`.
        unsafe { out.write(va) };
    }
    eprintln!("D3D12: slot 74 registered GPU VA {va:#x} ({page_count} pages)");
    com::S_OK
}

/// Slot 39, `CreateQueryHeap(D3D12_QUERY_HEAP_DESC*, REFIID, void**)`
/// (site `0x142481b2b`, IID `0d9658ae-ed45-469e-a61d-970ec583cab4`).
unsafe extern "system" fn create_query_heap(
    this: *mut c_void,
    desc: *const D3D12_QUERY_HEAP_DESC,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable COM output slot.
    unsafe { out.write(ptr::null_mut()) };
    if desc.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: `iid` is readable for 16 bytes.
    if unsafe { iid.read() } != ID3D12QueryHeap::IID {
        return com::E_NOINTERFACE;
    }
    let mut heap: Option<ID3D12QueryHeap> = None;
    let pc = &unsafe { device(this) }.pc;
    // SAFETY: Called on a Device object with a valid D3D12_QUERY_HEAP_DESC.
    let outcome = unsafe { pc.CreateQueryHeap(&*desc, &mut heap) };
    check_health(pc, "create_query_heap");
    match outcome {
        Ok(()) => {
            let Some(heap) = heap else {
                return com::E_POINTER;
            };
            // SAFETY: Transfer one COM reference to `out`.
            unsafe { out.write(heap.into_raw()) };
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

/// Slot 41, `CreateCommandSignature(D3D12_COMMAND_SIGNATURE_DESC*,
/// ID3D12RootSignature*, REFIID, void**)` (site `0x14247954e`, IID
/// `c36a797c-ec80-4f0a-8985-a7b2475082d1`).
unsafe extern "system" fn create_command_signature(
    this: *mut c_void,
    desc: *const D3D12_COMMAND_SIGNATURE_DESC,
    root_signature: *mut c_void,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable COM output slot.
    unsafe { out.write(ptr::null_mut()) };
    if desc.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: `iid` is readable for 16 bytes.
    if unsafe { iid.read() } != ID3D12CommandSignature::IID {
        return com::E_NOINTERFACE;
    }
    // SAFETY: `root_signature` is null or a PC `ID3D12RootSignature`.
    let root_sig = unsafe { ID3D12RootSignature::from_raw_borrowed(&root_signature) };
    let mut sig: Option<ID3D12CommandSignature> = None;
    // SAFETY: `desc` is readable.
    let mut sig_desc = unsafe { *desc };
    let mut normalized_args;
    if !sig_desc.pArgumentDescs.is_null() && sig_desc.NumArgumentDescs > 0 {
        // SAFETY: Caller provides `NumArgumentDescs` argument descriptors.
        let args = unsafe {
            std::slice::from_raw_parts(sig_desc.pArgumentDescs, sig_desc.NumArgumentDescs as usize)
        };
        if args.iter().any(|a| a.Type.0 == 105) {
            normalized_args = args.to_vec();
            for arg in &mut normalized_args {
                // Xbox-specific 12-byte indirect dispatch type 0x69 (site 0x1424795c6).
                if arg.Type.0 == 105 && sig_desc.ByteStride == 12 {
                    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                }
            }
            sig_desc.pArgumentDescs = normalized_args.as_ptr();
        }
    }
    // SAFETY: Called on a Device object with a valid D3D12_COMMAND_SIGNATURE_DESC.
    match unsafe {
        device(this)
            .pc
            .CreateCommandSignature(&sig_desc, root_sig, &mut sig)
    } {
        Ok(()) => {
            let Some(sig) = sig else {
                return com::E_POINTER;
            };
            // SAFETY: Transfer one COM reference to `out`.
            unsafe { out.write(sig.into_raw()) };
            com::S_OK
        }
        Err(err) => {
            let arg_types: Vec<i32> = if sig_desc.pArgumentDescs.is_null() {
                Vec::new()
            } else {
                // SAFETY: Caller provides `NumArgumentDescs` argument descriptors.
                unsafe {
                    std::slice::from_raw_parts(
                        sig_desc.pArgumentDescs,
                        sig_desc.NumArgumentDescs as usize,
                    )
                }
                .iter()
                .map(|a| a.Type.0)
                .collect()
            };
            eprintln!(
                "D3D12: CreateCommandSignature failed (stride {}, count {}, types {arg_types:?}, root_sig {}): {err}",
                sig_desc.ByteStride,
                sig_desc.NumArgumentDescs,
                !root_signature.is_null()
            );
            err.code().0
        }
    }
}

/// Slot 61, `CreateSamplerX(const D3D12XBOX_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE)`
/// (site `0x1412b9818`). Layout decoded from builder `0x1412b96b0`:
/// `+0x04` min, `+0x08` mag, `+0x0c` mip (1/2), `+0x14` reduction (0..3),
/// `+0x18..+0x20` AddressU/V/W, `+0x24/+0x28` Min/MaxLOD, `+0x30` MipLODBias,
/// `+0x34` MaxAnisotropy, `+0x40` ComparisonFunc, `+0x44` BorderColor[4].
unsafe extern "system" fn create_sampler_x(
    this: *mut c_void,
    desc: *const u8,
    dest_descriptor: usize,
) {
    if desc.is_null() {
        return;
    }
    // SAFETY: Caller provides an 0x54-byte Xbox sampler descriptor at `desc`.
    let (min_f, mag_f, mip_f, reduction, addr_u, addr_v, addr_w, min_lod, max_lod, mip_bias, max_aniso, cmp_func, border) = unsafe {
        (
            desc.add(0x04).cast::<u32>().read(),
            desc.add(0x08).cast::<u32>().read(),
            desc.add(0x0c).cast::<u32>().read(),
            desc.add(0x14).cast::<u32>().read(),
            desc.add(0x18).cast::<i32>().read(),
            desc.add(0x1c).cast::<i32>().read(),
            desc.add(0x20).cast::<i32>().read(),
            desc.add(0x24).cast::<f32>().read(),
            desc.add(0x28).cast::<f32>().read(),
            desc.add(0x30).cast::<f32>().read(),
            desc.add(0x34).cast::<u32>().read(),
            desc.add(0x40).cast::<i32>().read(),
            desc.add(0x44).cast::<[f32; 4]>().read(),
        )
    };
    let to_bit = |v: u32| if v >= 2 { 1i32 } else { 0i32 };
    let red = (reduction & 3) as i32;
    let basic = if to_bit(min_f) == 1 && to_bit(mag_f) == 1 && to_bit(mip_f) == 1 && max_aniso > 1
    {
        0x55
    } else {
        (to_bit(min_f) << 4) | (to_bit(mag_f) << 2) | to_bit(mip_f)
    };
    let filter = D3D12_FILTER(basic | (red << 7));
    let addr = |v: i32| D3D12_TEXTURE_ADDRESS_MODE(if (1..=5).contains(&v) { v } else { 1 });
    let pc_desc = D3D12_SAMPLER_DESC {
        Filter: filter,
        AddressU: addr(addr_u),
        AddressV: addr(addr_v),
        AddressW: addr(addr_w),
        MipLODBias: mip_bias,
        MaxAnisotropy: max_aniso.clamp(1, 16),
        ComparisonFunc: D3D12_COMPARISON_FUNC(if (1..=8).contains(&cmp_func) {
            cmp_func
        } else {
            1
        }),
        BorderColor: border,
        MinLOD: min_lod,
        MaxLOD: max_lod,
    };
    // SAFETY: Called on a Device object with a valid CPU descriptor handle.
    let pc = &unsafe { device(this) }.pc;
    unsafe {
        pc.CreateSampler(
            &pc_desc,
            D3D12_CPU_DESCRIPTOR_HANDLE {
                ptr: dest_descriptor,
            },
        );
    }
    check_health(pc, "create_sampler_x");
}

// ---- Pipeline state ---------------------------------------------------------

pub struct PipelineState {
    pub pc: ID3D12PipelineState,
}

const PIPELINE_STATE_SLOTS: usize = 16;

fn pipeline_state_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| com::vtable::<PipelineState>("ID3D12PipelineStateX", PIPELINE_STATE_SLOTS, &[]))
}

fn pipeline_subobject_layout(kind: i32) -> Option<(usize, usize, bool)> {
    use windows::Win32::Graphics::Direct3D12::*;
    use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;

    // The pair is word-aligned, while its payload keeps natural C alignment.
    fn layout<T>(is_shader: bool) -> (usize, usize, bool) {
        let payload = size_of::<i32>().next_multiple_of(align_of::<T>());
        ((payload + size_of::<T>()).next_multiple_of(align_of::<usize>()), payload, is_shader)
    }

    Some(match D3D12_PIPELINE_STATE_SUBOBJECT_TYPE(kind) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS
        | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS
        | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS
        | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS => {
            layout::<D3D12_SHADER_BYTECODE>(true)
        }
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE => layout::<usize>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT => layout::<D3D12_STREAM_OUTPUT_DESC>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND => layout::<D3D12_BLEND_DESC>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER => layout::<D3D12_RASTERIZER_DESC>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1 => layout::<D3D12_RASTERIZER_DESC1>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2 => layout::<D3D12_RASTERIZER_DESC2>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL => layout::<D3D12_DEPTH_STENCIL_DESC>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 => layout::<D3D12_DEPTH_STENCIL_DESC1>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2 => layout::<D3D12_DEPTH_STENCIL_DESC2>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT => layout::<D3D12_INPUT_LAYOUT_DESC>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS => layout::<D3D12_RT_FORMAT_ARRAY>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC => layout::<DXGI_SAMPLE_DESC>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO => layout::<D3D12_CACHED_PIPELINE_STATE>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING => layout::<D3D12_VIEW_INSTANCING_DESC>(false),
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK
        | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY
        | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT | D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS => layout::<u32>(false),
        _ => return None,
    })
}

const MAX_SHADER_BYTES: usize = 16 * 1024 * 1024;

unsafe fn check_shader(address: usize, len: usize) -> Result<(), i32> {
    if len == 0 && address == 0 {
        return Ok(());
    }
    if len > MAX_SHADER_BYTES || !is_readable_cpu_range(address as u64, len) {
        return Err(com::E_INVALIDARG);
    }
    // SAFETY: Caller owns the validated shader span throughout pipeline creation.
    let bytes = unsafe { std::slice::from_raw_parts(address as *const u8, len) };
    match crate::shader::classify(bytes) {
        Ok(crate::shader::Shader::Pc) => Ok(()),
        Ok(crate::shader::Shader::Xbox(dxil)) => {
            if std::env::var_os("XBOX_COMPAT_TRACE_PSO").is_some() {
                match crate::shader::native_programs(dxil) {
                    Ok(programs) => {
                        for program in programs {
                            eprintln!("D3D12: Xbox native shader {program:?}");
                            if program.stage == "PS" {
                                eprintln!("D3D12: constant pixel lowering: {:?}", program.constant_pixel_hlsl().map(|_| ()));
                            }
                        }
                    }
                    Err(error) => eprintln!("D3D12: could not read Xbox native shaders: {error}"),
                }
            }
            Err(com::E_NOTIMPL)
        }
        Err(error) => {
            eprintln!("D3D12: rejected shader container: {error}");
            Err(com::E_INVALIDARG)
        }
    }
}

unsafe fn check_stream(stream: *const u8, size: usize) -> Result<(), i32> {
    use windows::Win32::Graphics::Direct3D12::D3D12_SHADER_BYTECODE;
    if size > 65536 || !(stream as usize).is_multiple_of(align_of::<usize>())
        || !is_readable_cpu_range(stream as u64, size)
    {
        return Err(com::E_INVALIDARG);
    }
    let mut offset = 0;
    let mut unsupported_shader = false;
    while offset < size {
        if size - offset < size_of::<i32>() {
            return Err(com::E_INVALIDARG);
        }
        // SAFETY: The caller owns a valid-readable stream of at least size bytes.
        // Read fields alone so padding in the C struct pairs remains untouched.
        let item = unsafe { stream.add(offset) };
        let kind = unsafe { item.cast::<i32>().read() };
        let Some((stride, payload, is_shader)) = pipeline_subobject_layout(kind) else {
            return Err(com::E_NOTIMPL);
        };
        if stride > size - offset {
            return Err(com::E_INVALIDARG);
        }
        if is_shader {
            // SAFETY: The aligned native shader-bytecode entry fits in the stream.
            let shader = unsafe { item.add(payload).cast::<D3D12_SHADER_BYTECODE>().read() };
            // SAFETY: Both fields came from the validated stream.
            match unsafe { check_shader(shader.pShaderBytecode as usize, shader.BytecodeLength) } {
                Ok(()) => {}
                Err(com::E_NOTIMPL) => unsupported_shader = true,
                Err(error) => return Err(error),
            }
        }
        offset += stride;
    }
    if unsupported_shader { Err(com::E_NOTIMPL) } else { Ok(()) }
}

/// Slot 62 (`+0x1f0`), `CreateComputePipelineStateX(const D3D12_COMPUTE_PIPELINE_STATE_DESC*,
/// u64, u64, REFIID, void**)` (site `0x14247fe66`).
unsafe extern "system" fn create_compute_pipeline_state_x(
    this: *mut c_void,
    desc: *const D3D12_COMPUTE_PIPELINE_STATE_DESC,
    _ext0: u64,
    _ext1: u64,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable COM output slot.
    unsafe { out.write(ptr::null_mut()) };
    if desc.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Both descriptors are readable for their ABI-defined sizes.
    let (compute_desc, req_iid) = unsafe { (desc.read(), iid.read()) };
    if req_iid != ID3D12PipelineState::IID {
        return com::E_NOINTERFACE;
    }
    // SAFETY: The code span comes from the caller's compute descriptor.
    if let Err(error) = unsafe {
        check_shader(compute_desc.CS.pShaderBytecode as usize, compute_desc.CS.BytecodeLength)
    } {
        return error;
    }
    // SAFETY: Called on a Device object with a non-XDAT compute PSO description.
    match unsafe { device(this).pc.CreateComputePipelineState::<ID3D12PipelineState>(&compute_desc) } {
        Ok(pso) => {
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    pipeline_state_vtable(),
                    "ID3D12PipelineStateX",
                    Some(req_iid.to_u128().to_le_bytes()),
                    PipelineState { pc: pso },
                );
            }
            com::S_OK
        }
        Err(err) => err.code().0,
    }
}

/// Slot 57 at 0x142477578 walks pipeline records and skips those that
/// cannot be loaded. The embedded Xbox pipeline format is unsupported.
unsafe extern "system" fn load_graphics_cache(
    _this: *mut c_void,
    desc: *const u64,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() || desc.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: The call site passes a writable output and a readable IID.
    unsafe { out.write(ptr::null_mut()) };
    if unsafe { iid.read() } != ID3D12PipelineState::IID {
        return com::E_NOINTERFACE;
    }
    static LOGGED: std::sync::Once = std::sync::Once::new();
    LOGGED.call_once(|| eprintln!("D3D12: slot 57 declined Xbox graphics pipeline record"));
    com::E_NOTIMPL
}

/// Slot 67 (`+0x218`), cached compute/pipeline load `(desc, REFIID, void**)`
/// (site `0x1424800d5`). Returning `E_NOTIMPL` causes `0x14247fe39` to fall
/// back cleanly to slot 62 (`CreateComputePipelineStateX`).
unsafe extern "system" fn load_cached_pipeline_state(
    _this: *mut c_void,
    _desc: *const c_void,
    _iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if !out.is_null() {
        // SAFETY: `out` is writable.
        unsafe { out.write(ptr::null_mut()) };
    }
    com::E_NOTIMPL
}

/// Slot 86, `CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)`
/// (site `0x142479a87`, preferred base `0x14086f090` stream builder, IID `ID3D12PipelineState`).
unsafe extern "system" fn create_pipeline_state(
    this: *mut c_void,
    desc: *const D3D12_PIPELINE_STATE_STREAM_DESC,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable COM output parameter.
    unsafe { out.write(ptr::null_mut()) };
    if desc.is_null() || iid.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Both descriptors are readable for their ABI-defined sizes.
    let (stream_desc, req_iid) = unsafe { (desc.read(), iid.read()) };
    if req_iid != ID3D12PipelineState::IID {
        return com::E_NOINTERFACE;
    }
    let stream_ptr = stream_desc.pPipelineStateSubobjectStream.cast::<u8>();
    // SAFETY: The code spans come from the caller's pipeline stream.
    if let Err(error) = unsafe { check_stream(stream_ptr, stream_desc.SizeInBytes) } {
        return error;
    }
    // SAFETY: Called on a Device object.
    let pc = &unsafe { device(this) }.pc;
    let pre_reason = unsafe { pc.GetDeviceRemovedReason() };
    if let Err(err) = pre_reason {
        eprintln!("D3D12: device already removed before slot 86: {err}");
    }
    let dev2 = match pc.cast::<ID3D12Device2>() {
        Ok(d) => d,
        Err(err) => return err.code().0,
    };
    // SAFETY: Forwarding the stream descriptor to PC ID3D12Device2::CreatePipelineState.
    match unsafe { dev2.CreatePipelineState::<ID3D12PipelineState>(&stream_desc) } {
        Ok(pso) => {
            // SAFETY: `out` is writable.
            unsafe {
                *out = Object::create_for(
                    pipeline_state_vtable(),
                    "ID3D12PipelineStateX",
                    Some(req_iid.to_u128().to_le_bytes()),
                    PipelineState { pc: pso },
                );
            }
            com::S_OK
        }
        Err(err) => {
            if let Ok(iq) = pc.cast::<ID3D12InfoQueue>() {
                // SAFETY: Reading stored debug messages from ID3D12InfoQueue.
                let n = unsafe { iq.GetNumStoredMessages() };
                for i in 0..n.min(16) {
                    let mut len = 0usize;
                    if unsafe { iq.GetMessage(i, None, &mut len) }.is_ok() && len > 0 {
                        let mut buf = vec![0u8; len];
                        let msg_ptr = buf.as_mut_ptr().cast::<D3D12_MESSAGE>();
                        if unsafe { iq.GetMessage(i, Some(msg_ptr), &mut len) }.is_ok() {
                            // SAFETY: `msg_ptr` is initialized by GetMessage.
                            let text = unsafe {
                                std::ffi::CStr::from_ptr((*msg_ptr).pDescription.cast())
                                    .to_string_lossy()
                            };
                            eprintln!("  D3D12InfoQueue[{i}]: {text}");
                        }
                    }
                }
                unsafe { iq.ClearStoredMessages() };
            }
            let post_reason = unsafe { pc.GetDeviceRemovedReason() };
            eprintln!("D3D12: slot 86 CreatePipelineState failed: {err} (removed={post_reason:?})");
            err.code().0
        }
    }
}

// ---- XboxBvhBuilder ---------------------------------------------------------

/// Caller allocates 0x18 bytes (site `0x142479430`) and passes them as `this`.
#[repr(C)]
struct XboxBvhBuilder {
    device: *mut c_void,
    morton_64bit: bool,
    flag: bool,
}

const _: () = assert!(std::mem::size_of::<XboxBvhBuilder>() <= 0x18);

unsafe extern "system" fn bvh_ctor(
    this: *mut XboxBvhBuilder,
    dev: *mut c_void,
    flag: bool,
) -> *mut XboxBvhBuilder {
    if !this.is_null() {
        // SAFETY: Caller allocated 0x18 bytes at `this`.
        unsafe {
            this.write(XboxBvhBuilder {
                device: dev,
                morton_64bit: false,
                flag,
            });
        }
    }
    this
}

unsafe extern "system" fn bvh_dtor(this: *mut XboxBvhBuilder) {
    if !this.is_null() {
        // SAFETY: Valid `XboxBvhBuilder` instance.
        unsafe { (*this).device = ptr::null_mut() };
    }
}

unsafe extern "system" fn bvh_set_64bit_morton(this: *mut XboxBvhBuilder, enabled: bool) {
    if !this.is_null() {
        // SAFETY: Valid `XboxBvhBuilder` instance.
        unsafe { (*this).morton_64bit = enabled };
    }
}

unsafe extern "system" fn bvh_prebuild_info(
    this: *mut XboxBvhBuilder,
    inputs: *const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS,
    _stream_desc: *const c_void,
    out: *mut D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO,
) {
    if this.is_null() || inputs.is_null() || out.is_null() {
        return;
    }
    // SAFETY: Valid `XboxBvhBuilder` holding our Device pointer.
    let dev = unsafe { (*this).device };
    if dev.is_null() {
        return;
    }
    // SAFETY: Forward raytracing prebuild query to ID3D12Device5 on PC.
    if let Ok(dev5) = unsafe { device(dev) }.pc.cast::<ID3D12Device5>() {
        let mut info = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO::default();
        // SAFETY: Valid inputs and output pointer.
        unsafe { dev5.GetRaytracingAccelerationStructurePrebuildInfo(&*inputs, &mut info) };
        // SAFETY: `out` is writable.
        unsafe { out.write(info) };
    }
}

// ---- xg_xs.dll --------------------------------------------------------------

/// `HRESULT XGSuggestSwizzleMode(const XG_RESOURCE_DESC* desc, UINT flags,
/// UINT* out_swizzle_mode)` (sites `0x140c4b3ce`, `0x144eccca2`). Writes
/// `0x100` (linear/standard mode matching the game's fallback at `0x144eccb6a`),
/// since PC `D3D12` resource creation maps Xbox layouts to `UNKNOWN`.
unsafe extern "system" fn xg_suggest_swizzle_mode(
    desc: *const c_void,
    _flags: u32,
    out_swizzle_mode: *mut u32,
) -> i32 {
    if desc.is_null() || out_swizzle_mode.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable output u32 at `out_swizzle_mode`.
    unsafe { out_swizzle_mode.write(0x100) };
    S_OK
}

/// Xbox `XG_TEXTURE1D_DESC` / `XG_TEXTURE2D_DESC` / `XG_TEXTURE3D_DESC` header
/// (0x40 bytes, built at `0x144ecc7f0` and `0x144ecc9b0`).
#[derive(Clone, Copy)]
struct XgTexDesc {
    dimension: u32,
    width: u32,
    height: u32,
    depth_or_array: u16,
    mip_levels: u16,
    format: u32,
}

#[derive(Clone, Copy)]
struct XgMipLayout {
    size_bytes: u64,
    slice_2d_bytes: u64,
    offset_bytes: u64,
    pitch_pixels: u32,
    pitch_bytes: u32,
    rows: u32,
    row_bytes: u32,
}

struct XgComputer {
    desc: XgTexDesc,
    total_size: u64,
    base_alignment: u64,
    mips: Vec<XgMipLayout>,
}

/// Returns `(block_dim, bytes_per_block)` for common DXGI formats.
fn dxgi_format_block(fmt: u32) -> (u32, u32) {
    match fmt {
        1..=4 => (1, 16),                  // R32G32B32A32
        5..=8 => (1, 12),                  // R32G32B32
        9..=22 => (1, 8),                  // R16G16B16A16 / R32G32
        23..=45 | 87..=93 => (1, 4),       // R10G10B10A2 / R8G8B8A8 / R32 / B8G8R8A8
        48..=59 => (1, 2),                 // R8G8 / R16 / D16
        60..=66 => (1, 1),                 // R8 / A8
        70..=72 | 79..=81 => (4, 8),       // BC1 / BC4
        73..=78 | 82..=84 | 94..=99 => (4, 16), // BC2 / BC3 / BC5 / BC6H / BC7
        _ => (1, 4),
    }
}

fn compute_xg_layout(desc: XgTexDesc) -> XgComputer {
    let (block_dim, block_bytes) = dxgi_format_block(desc.format);
    let mips_count = desc.mip_levels.clamp(1, 15) as usize;
    let slices = if desc.dimension == 4 {
        1u64
    } else {
        desc.depth_or_array.max(1) as u64
    };
    let mut mips = Vec::with_capacity(mips_count);
    let mut offset = 0u64;
    for m in 0..mips_count {
        let w = (desc.width >> m).max(1);
        let h = (desc.height >> m).max(1);
        let d = if desc.dimension == 4 {
            ((desc.depth_or_array as u32) >> m).max(1) as u64
        } else {
            1
        };
        let bw = w.div_ceil(block_dim);
        let bh = h.div_ceil(block_dim);
        let row_bytes = bw * block_bytes;
        let pitch_bytes = (row_bytes + 255) & !255;
        let pitch_pixels = (pitch_bytes / block_bytes) * block_dim;
        let slice_2d = (pitch_bytes as u64) * (bh as u64);
        let mip_size = (slice_2d * d * slices + 255) & !255;
        mips.push(XgMipLayout {
            size_bytes: mip_size,
            slice_2d_bytes: slice_2d,
            offset_bytes: offset,
            pitch_pixels,
            pitch_bytes,
            rows: bh * (d as u32),
            row_bytes,
        });
        offset += mip_size;
    }
    let total_size = ((offset.max(4096)) + 65535) & !65535;
    XgComputer {
        desc,
        total_size,
        base_alignment: 65536,
        mips,
    }
}

const XG_COMPUTER_SLOTS: usize = 16;

fn xg_computer_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        // Non-IUnknown interface: slot 0 is AddRef, slot 1 is Release
        // (sites 0x14034428d, 0x1416f7233, 0x145121a8f).
        com::vtable::<XgComputer>(
            "XGTextureAddressComputer",
            XG_COMPUTER_SLOTS,
            &[
                (0, com::add_ref::<XgComputer> as *const () as usize),
                (1, com::release::<XgComputer> as *const () as usize),
                (2, xg_get_resource_layout as *const () as usize),
                (5, xg_validate_address as *const () as usize),
                (7, xg_get_resource_size_bytes as *const () as usize),
                (8, xg_copy_into_subresource as *const () as usize),
                (10, xg_get_resource_tiling as *const () as usize),
            ],
        )
    })
}

/// `HRESULT XGCreateTextureComputer(const XG_TEXTURE_DESC* desc,
/// XGTextureAddressComputer** out)` (sites `0x140344235`, `0x140979c75`,
/// `0x1416f7141`, `0x145121a5e`).
unsafe extern "system" fn xg_create_texture_computer(
    desc: *const u8,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller provides a writable COM-like output pointer.
    unsafe { out.write(ptr::null_mut()) };
    if desc.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: `desc` points to an 0x40-byte XG_TEXTURE_DESC.
    let parsed = unsafe {
        XgTexDesc {
            dimension: desc.cast::<u32>().read(),
            width: desc.add(0x10).cast::<u64>().read().max(1) as u32,
            height: desc.add(0x18).cast::<u32>().read().max(1),
            depth_or_array: desc.add(0x1c).cast::<u16>().read().max(1),
            mip_levels: desc.add(0x1e).cast::<u16>().read().max(1),
            format: desc.add(0x20).cast::<u32>().read(),
        }
    };
    let computer = compute_xg_layout(parsed);
    // SAFETY: `out` is writable.
    unsafe { out.write(Object::create(xg_computer_vtable(), computer)) };
    S_OK
}

/// Slot 2 (`+0x10`), `GetResourceLayout(XG_RESOURCE_LAYOUT* out) -> HRESULT`
/// (sites `0x140979c9f`, `0x145121a84`). Struct size is `0x1b38` bytes
/// (`0x18` header + 4 * `0x6c8` planes; each plane has `0x38` header + 15 * `0x70` mips).
unsafe extern "system" fn xg_get_resource_layout(this: *mut c_void, out: *mut u8) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: Caller allocates 0x1b38 bytes at `out` (stack frames at 0x140979c48, 0x145121a2b).
    unsafe { ptr::write_bytes(out, 0, 0x1b38) };
    // SAFETY: `this` is a live XgComputer object.
    let comp = &unsafe { Object::<XgComputer>::get(this) }.value;
    // SAFETY: Writing validated layout offsets inside the zeroed 0x1b38-byte buffer.
    unsafe {
        out.cast::<u64>().write(comp.total_size);
        out.add(0x08).cast::<u64>().write(comp.base_alignment);
        out.add(0x10).cast::<u32>().write(comp.mips.len() as u32);
        out.add(0x14).cast::<u32>().write(1); // Planes
        out.add(0x18).cast::<u64>().write(comp.total_size); // Plane[0].SizeBytes
        for (i, mip) in comp.mips.iter().enumerate() {
            let m = out.add(0x50 + i * 0x70);
            m.cast::<u64>().write(mip.size_bytes);
            m.add(0x08).cast::<u64>().write(mip.slice_2d_bytes);
            m.add(0x10).cast::<u64>().write(mip.offset_bytes);
            m.add(0x18).cast::<u32>().write(mip.pitch_pixels);
            m.add(0x1c).cast::<u32>().write(mip.pitch_bytes);
        }
    }
    S_OK
}

/// Slot 5 (`+0x28`), address check at site `0x140979dad`.
unsafe extern "system" fn xg_validate_address(
    _this: *mut c_void,
    addr: *const c_void,
    _prev: *const c_void,
) -> u8 {
    u8::from(!addr.is_null())
}

/// Slot 7 (`+0x38`), `GetResourceSizeBytes() -> u64` (site `0x140979d97`).
unsafe extern "system" fn xg_get_resource_size_bytes(this: *mut c_void) -> u64 {
    // SAFETY: `this` is a live XgComputer object.
    unsafe { Object::<XgComputer>::get(this) }.value.total_size
}

/// Slot 8 (`+0x40`), `CopyIntoSubresource` (site `0x1416f71fb`).
unsafe extern "system" fn xg_copy_into_subresource(
    this: *mut c_void,
    dest_base: *mut u8,
    _plane: u32,
    subresource: u32,
    src: *const u8,
    src_row_pitch: u32,
    src_slice_pitch: u32,
) -> i32 {
    if dest_base.is_null() || src.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: `this` is a live XgComputer object.
    let comp = &unsafe { Object::<XgComputer>::get(this) }.value;
    let mip_count = comp.mips.len().max(1);
    let mip_idx = (subresource as usize) % mip_count;
    let slice_idx = (subresource as usize) / mip_count;
    let mip = comp.mips[mip_idx];
    let slice_offset = (slice_idx as u64) * mip.slice_2d_bytes;
    let copy_bytes = (mip.row_bytes as usize).min(src_row_pitch as usize);
    let _ = src_slice_pitch;
    if copy_bytes == 0 {
        return S_OK;
    }
    // SAFETY: Caller provides valid CPU memory at `dest_base` (>= total_size) and `src`.
    unsafe {
        let dst = dest_base.add((mip.offset_bytes + slice_offset) as usize);
        for row in 0..(mip.rows as usize) {
            ptr::copy_nonoverlapping(
                src.add(row * (src_row_pitch as usize)),
                dst.add(row * (mip.pitch_bytes as usize)),
                copy_bytes,
            );
        }
    }
    S_OK
}

/// Slot 10 (`+0x50`), `GetResourceTiling` (site `0x140344283`).
unsafe extern "system" fn xg_get_resource_tiling(
    this: *mut c_void,
    num_tiles_out: *mut u32,
    packed_mip_desc_out: *mut u8,
    tile_shape_out: *mut u32,
    num_subresource_tilings_inout: *mut u32,
    first_subresource: u32,
    subresource_tilings_out: *mut u8,
) {
    // SAFETY: `this` is a live XgComputer object.
    let comp = &unsafe { Object::<XgComputer>::get(this) }.value;
    let (_, block_bytes) = dxgi_format_block(comp.desc.format);
    let (tile_w, tile_h) = match block_bytes {
        1 => (256u32, 256u32),
        2 => (256, 128),
        4 => (128, 128),
        8 => (128, 64),
        _ => (64, 64),
    };
    let (block_dim, _) = dxgi_format_block(comp.desc.format);
    let tile_px_w = tile_w * block_dim;
    let tile_px_h = tile_h * block_dim;
    let total_mips = comp.mips.len();
    // Caller at 0x1403442af asserts (NumStandardMips + (NumPackedMips > 0)) < 7.
    let mut std_mips = 0usize;
    let mut std_tiles_per_slice = 0u32;
    let mut tilings = Vec::new();
    for m in 0..total_mips.min(5) {
        let mw = (comp.desc.width >> m).max(1);
        let mh = (comp.desc.height >> m).max(1);
        if mw < tile_px_w || mh < tile_px_h {
            break;
        }
        let wt = mw.div_ceil(tile_px_w);
        let ht = mh.div_ceil(tile_px_h);
        tilings.push((wt, ht as u16, 1u16, std_tiles_per_slice));
        std_tiles_per_slice += wt * ht;
        std_mips += 1;
    }
    let packed_mips = total_mips.saturating_sub(std_mips);
    let packed_tiles = u32::from(packed_mips > 0);
    let slices = comp.desc.depth_or_array.max(1) as u32;
    let total_tiles = slices * (std_tiles_per_slice + packed_tiles);
    // SAFETY: Caller passes writable output pointers as seen at 0x140344242.
    unsafe {
        if !num_tiles_out.is_null() {
            num_tiles_out.write(total_tiles);
        }
        if !packed_mip_desc_out.is_null() {
            packed_mip_desc_out.write(std_mips as u8);
            packed_mip_desc_out.add(1).write(packed_mips as u8);
            packed_mip_desc_out.add(4).cast::<u32>().write(packed_tiles);
            packed_mip_desc_out
                .add(8)
                .cast::<u32>()
                .write(std_tiles_per_slice);
        }
        if !tile_shape_out.is_null() {
            tile_shape_out.write(tile_px_w);
            tile_shape_out.add(1).write(tile_px_h);
            tile_shape_out.add(2).write(1);
        }
        if !num_subresource_tilings_inout.is_null() {
            let cap = num_subresource_tilings_inout.read() as usize;
            let start = first_subresource as usize;
            let avail = tilings.len().saturating_sub(start).min(cap);
            num_subresource_tilings_inout.write(avail as u32);
            if !subresource_tilings_out.is_null() {
                for (i, &(wt, ht, dt, st)) in tilings[start..start + avail].iter().enumerate() {
                    let entry = subresource_tilings_out.add(i * 12);
                    entry.cast::<u32>().write(wt);
                    entry.add(4).cast::<u16>().write(ht);
                    entry.add(6).cast::<u16>().write(dt);
                    entry.add(8).cast::<u32>().write(st);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;


    #[test]
    #[ignore = "requires a Direct3D 12 adapter"]
    fn gpu_draws_translated_pixel_shader_with_guest_rasterizer_and_index_state() {
        use windows::Win32::Graphics::{
            Direct3D::{Fxc::D3DCompile, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST},
            Direct3D12::*,
            Dxgi::Common::{DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SAMPLE_DESC},
        };
        use windows::core::{s, PCSTR};

        const SHADER: &[u8] = br"
            float4 vs(uint id : SV_VertexID) : SV_Position {
                float2 vertices[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
                return float4(vertices[id], 0, 1);
            }
        ";
        const WIDTH: i32 = 8;
        const HEIGHT: i32 = 8;
        const INDEX_ADDRESS: u64 = 0x1_0000;
        #[repr(C, align(8))]
        struct Subobject<T> {
            kind: D3D12_PIPELINE_STATE_SUBOBJECT_TYPE,
            data: T,
        }
        fn subobject<T>(kind: D3D12_PIPELINE_STATE_SUBOBJECT_TYPE, data: T) -> Subobject<T> {
            Subobject { kind, data }
        }
        #[repr(C)]
        struct Stream {
            root: Subobject<*mut c_void>,
            vertex: Subobject<D3D12_SHADER_BYTECODE>,
            pixel: Subobject<D3D12_SHADER_BYTECODE>,
            rasterizer: Subobject<D3D12_RASTERIZER_DESC>,
            depth: Subobject<D3D12_DEPTH_STENCIL_DESC>,
            topology: Subobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE>,
            targets: Subobject<D3D12_RT_FORMAT_ARRAY>,
        }
        // SAFETY: All pointers refer to test-owned descriptors and resources. The
        // queue's completion fence is observed before native resources are dropped.
        unsafe {
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).unwrap();
            let device = device.unwrap();
            let queue: ID3D12CommandQueue = device.CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                Type: D3D12_COMMAND_LIST_TYPE_DIRECT,
                ..Default::default()
            }).unwrap();

            let compile = |source: &[u8], entry: PCSTR, target: PCSTR| {
                let mut blob = None;
                D3DCompile(source.as_ptr().cast(), source.len(), PCSTR::null(), None,
                    None, entry, target, 0, 0, &mut blob, None).unwrap();
                blob.unwrap()
            };
            let guest_shader = crate::shader::tests::constant_pixel_fixture();
            let programs = crate::shader::native_programs(&guest_shader).unwrap();
            let pixel_source = programs[0].constant_pixel_hlsl().unwrap();
            let vs = compile(SHADER, s!("vs"), s!("vs_5_1"));
            let ps = compile(pixel_source.as_bytes(), s!("ps"), s!("ps_5_1"));
            let bytecode = |blob: &ID3DBlob| D3D12_SHADER_BYTECODE {
                pShaderBytecode: blob.GetBufferPointer(),
                BytecodeLength: blob.GetBufferSize(),
            };
            let mut blob = None;
            D3D12SerializeRootSignature(&D3D12_ROOT_SIGNATURE_DESC::default(),
                D3D_ROOT_SIGNATURE_VERSION_1, &mut blob, None).unwrap();
            let blob = blob.unwrap();
            let root: ID3D12RootSignature = device.CreateRootSignature(0,
                std::slice::from_raw_parts(blob.GetBufferPointer().cast(), blob.GetBufferSize())).unwrap();
            let sample_desc = DXGI_SAMPLE_DESC { Count: 1, Quality: 0 };
            let format = DXGI_FORMAT_R8G8B8A8_UNORM;
            let mut targets = D3D12_RT_FORMAT_ARRAY { NumRenderTargets: 1, ..Default::default() };
            targets.RTFormats[0] = format;
            let mut stream = Stream {
                root: subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root.as_raw()),
                vertex: subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, bytecode(&vs)),
                pixel: subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, bytecode(&ps)),
                rasterizer: subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC {
                    FillMode: D3D12_FILL_MODE_SOLID,
                    CullMode: D3D12_CULL_MODE_NONE,
                    DepthClipEnable: true.into(),
                    ..Default::default()
                }),
                depth: subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC {
                    DepthFunc: D3D12_COMPARISON_FUNC_ALWAYS,
                    ..Default::default()
                }),
                topology: subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                    D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE),
                targets: subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, targets),
            };
            let stream_desc = D3D12_PIPELINE_STATE_STREAM_DESC {
                SizeInBytes: size_of::<Stream>(),
                pPipelineStateSubobjectStream: ptr::from_mut(&mut stream).cast(),
            };
            let layer_device = Object::create(device_vtable(), Device {
                pc: device.clone(), params: [0; DEVICE_PARAMS_SIZE], va_mappings: Arc::default(),
            });
            let mut pipeline = ptr::null_mut();
            assert_eq!(create_pipeline_state(layer_device, &stream_desc, &ID3D12PipelineState::IID, &mut pipeline), com::S_OK);

            let create = |heap_type, desc: &D3D12_RESOURCE_DESC, state| {
                let mut resource: Option<ID3D12Resource> = None;
                device.CreateCommittedResource(&D3D12_HEAP_PROPERTIES {
                    Type: heap_type, CreationNodeMask: 1, VisibleNodeMask: 1,
                    ..Default::default()
                }, D3D12_HEAP_FLAG_NONE, desc, state, None, &mut resource).unwrap();
                resource.unwrap()
            };
            let target_desc = D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                Width: WIDTH as u64, Height: HEIGHT as u32, DepthOrArraySize: 1, MipLevels: 1,
                Format: format, SampleDesc: sample_desc, Flags: D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                ..Default::default()
            };
            let target = create(D3D12_HEAP_TYPE_DEFAULT, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET);
            let heap: ID3D12DescriptorHeap = device.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: D3D12_DESCRIPTOR_HEAP_TYPE_RTV, NumDescriptors: 1, ..Default::default()
            }).unwrap();
            let rtv = heap.GetCPUDescriptorHandleForHeapStart();
            device.CreateRenderTargetView(&target, None, rtv);
            let buffer_desc = |width| D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                Width: width, Height: 1, DepthOrArraySize: 1, MipLevels: 1,
                SampleDesc: sample_desc, Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                ..Default::default()
            };
            let mut footprint = D3D12_PLACED_SUBRESOURCE_FOOTPRINT::default();
            let mut size = 0;
            device.GetCopyableFootprints(&target_desc, 0, 1, 0, Some(&mut footprint), None, None, Some(&mut size));
            let readback = create(D3D12_HEAP_TYPE_READBACK, &buffer_desc(size), D3D12_RESOURCE_STATE_COPY_DEST);
            let indices = create(D3D12_HEAP_TYPE_UPLOAD, &buffer_desc(6), D3D12_RESOURCE_STATE_GENERIC_READ);
            let mut mapped = ptr::null_mut();
            indices.Map(0, None, Some(&mut mapped)).unwrap();
            ptr::copy_nonoverlapping([0u16, 1, 2].as_ptr(), mapped.cast(), 3);
            indices.Unmap(0, None);

            lock(&Object::<Device>::get(layer_device).value.va_mappings).push(GpuVaMapping {
                xbox_va: INDEX_ADDRESS, size: 6, gpu_va: indices.GetGPUVirtualAddress(), resource: indices,
            });
            let direct = D3D12_COMMAND_LIST_TYPE_DIRECT.0;
            let mut allocator = ptr::null_mut();
            assert_eq!(create_command_allocator(layer_device, direct, ptr::null(), &mut allocator), com::S_OK);
            let mut list = ptr::null_mut();
            assert_eq!(create_command_list(layer_device, 0, direct, allocator, ptr::null_mut(), ptr::null(), &mut list), com::S_OK);
            let mut empty = ptr::null_mut();
            assert_eq!(create_command_list(layer_device, 0, direct, allocator, ptr::null_mut(), ptr::null(), &mut empty), com::S_OK);
            assert_eq!(list_close(empty), com::S_OK);
            assert!(lock(&CommandListObject::get(empty).value.recording).active.backend.recording.get().is_none());
            assert_eq!(list_reset(empty, allocator, ptr::null_mut()), com::S_OK);
            assert_eq!(list_close(empty), com::S_OK);
            list_set_pipeline_state(list, pipeline);
            com::release::<PipelineState>(pipeline);
            list_clear_render_target(list, rtv.ptr, &[0.0, 0.0, 0.0, 1.0], 0, ptr::null());
            list_set_render_targets(list, 1, &rtv, 0, ptr::null());
            list_set_graphics_root_signature(list, root.as_raw());
            list_set_primitive_topology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST.0);
            list_set_viewports(list, 1, &D3D12_VIEWPORT {
                Width: WIDTH as f32, Height: HEIGHT as f32, MaxDepth: 1.0, ..Default::default()
            });
            list_set_scissors(list, 1, &RECT { left: 0, top: 0, right: WIDTH / 2, bottom: HEIGHT / 2 });
            list_draw_instanced(list, 3, 1, 0, 0);
            list_set_scissors(list, 1, &RECT { left: WIDTH / 2, top: 0, right: WIDTH, bottom: HEIGHT / 2 });
            list_set_index_buffer(list, &D3D12_INDEX_BUFFER_VIEW {
                BufferLocation: INDEX_ADDRESS, SizeInBytes: 6, Format: DXGI_FORMAT_R16_UINT,
            });
            // A CPU descriptor may be reused after OMSetRenderTargets returns.
            // The continuation should still draw to the original target.
            let other = create(D3D12_HEAP_TYPE_DEFAULT, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET);
            device.CreateRenderTargetView(&other, None, rtv);
            let gate = std::sync::atomic::AtomicU64::new(1);
            list_wait_for_value(list, gate.as_ptr() as usize, 7, 1, 1);
            list_draw_indexed_instanced(list, 3, 1, 0, 0, 0);
            let recording = lock(&CommandListObject::get(list).value.recording);
            let transition = D3D12_RESOURCE_TRANSITION_BARRIER {
                pResource: std::mem::ManuallyDrop::new(Some(target.clone())),
                Subresource: D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                StateBefore: D3D12_RESOURCE_STATE_RENDER_TARGET, StateAfter: D3D12_RESOURCE_STATE_COPY_SOURCE,
            };
            let mut barrier = D3D12_RESOURCE_BARRIER {
                Type: D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                Anonymous: D3D12_RESOURCE_BARRIER_0 { Transition: std::mem::ManuallyDrop::new(transition) },
                ..Default::default()
            };
            recording.active.pc().ResourceBarrier(std::slice::from_ref(&barrier));
            std::mem::ManuallyDrop::drop(&mut (*barrier.Anonymous.Transition).pResource);
            let mut src = D3D12_TEXTURE_COPY_LOCATION {
                pResource: std::mem::ManuallyDrop::new(Some(target)), Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
            };
            let mut dst = D3D12_TEXTURE_COPY_LOCATION {
                pResource: std::mem::ManuallyDrop::new(Some(readback.clone())), Type: D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { PlacedFootprint: footprint },
            };
            recording.active.pc().CopyTextureRegion(&dst, 0, 0, 0, &src, None);
            drop(recording);
            assert_eq!(list_close(list), com::S_OK);
            let queue = Object::create(queue_vtable(), CommandQueue { pc: queue, presenter: Mutex::new(None) });
            queue_execute(queue, 3, [empty, list, empty].as_ptr());
            assert!(lock(&CommandListObject::get(empty).value.recording).active.backend.recording.get().is_none());
            device.GetDeviceRemovedReason().unwrap();
            let mut pixels = ptr::null_mut();
            readback.Map(0, None, Some(&mut pixels)).unwrap();
            for y in 0..HEIGHT as usize {
                for x in 0..WIDTH as usize {
                    let pixel = pixels.cast::<u8>().add(y * footprint.Footprint.RowPitch as usize + x * 4).cast::<[u8; 4]>().read();
                    let expected = if y < HEIGHT as usize / 2 { [255, 64, 128, 255] } else { [0, 0, 0, 255] };
                    assert_eq!(pixel, expected, "pixel ({x}, {y})");
                }
            }
            readback.Unmap(0, Some(&D3D12_RANGE::default()));
            std::mem::ManuallyDrop::drop(&mut src.pResource);
            std::mem::ManuallyDrop::drop(&mut dst.pResource);
            com::release_with_prefix::<CommandList, UnsafeCell<XboxListFields>>(list);
            com::release::<CommandQueue>(queue);
            com::release::<CommandAllocator>(allocator);
            com::release_with_prefix::<CommandList, UnsafeCell<XboxListFields>>(empty);
            com::release::<Device>(layer_device);
        }
    }

    #[test]
    #[ignore = "requires a Direct3D 12 adapter supporting shared file-mapping heaps"]
    fn gpu_reads_an_unaligned_shared_buffer_slice() {
        use windows::Win32::Graphics::Direct3D12::*;
        use windows::Win32::System::Memory::MEM_RELEASE;
        // SAFETY: Own the shared view and all GPU resources until the queue is done.
        unsafe {
            let mut pc = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut pc).unwrap();
            let dev = Device {
                pc: pc.unwrap(),
                params: [0; DEVICE_PARAMS_SIZE],
                va_mappings: Arc::default(),
            };
            let pool = xmem::allocate_shared_pool(0x10000);
            assert!(!pool.is_null());
            let address = pool.byte_add(0x6fc0);
            let desc = D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                Width: 16,
                Height: 1,
                DepthOrArraySize: 1,
                MipLevels: 1,
                SampleDesc: windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC {
                    Count: 1, Quality: 0,
                },
                Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                ..Default::default()
            };
            let mut raw = ptr::null_mut();
            assert_eq!(create_buffer_slice(&dev, address as u64, desc, &mut raw), com::S_OK);
            let slice = buffer_slice(raw).unwrap();
            assert_eq!(slice.gpu_va, slice.parent.GetGPUVirtualAddress() + 0x6fc0);
            assert_eq!(view_first_element(slice.offset, 16, 0, 4, 0, 39), Some(0x6fc0 / 4));
            let test = [2u32, 3, 5, 7];
            let mut map = ptr::null_mut();
            assert_eq!(slice_map(raw, 0, ptr::null(), &mut map), com::S_OK);
            assert_eq!(map, address);
            ptr::copy_nonoverlapping(test.as_ptr(), map.cast::<u32>(), test.len());

            let direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
            let queue: ID3D12CommandQueue = dev.pc.CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                Type: direct, ..Default::default()
            }).unwrap();
            let allocator: ID3D12CommandAllocator = dev.pc.CreateCommandAllocator(direct).unwrap();
            let list: ID3D12GraphicsCommandList =
                dev.pc.CreateCommandList(0, direct, &allocator, None::<&ID3D12PipelineState>).unwrap();
            let mut readback: Option<ID3D12Resource> = None;
            dev.pc.CreateCommittedResource(
                &D3D12_HEAP_PROPERTIES {
                    Type: D3D12_HEAP_TYPE_READBACK,
                    CreationNodeMask: 1,
                    VisibleNodeMask: 1,
                    ..Default::default()
                },
                D3D12_HEAP_FLAG_NONE,
                &D3D12_RESOURCE_DESC { Flags: D3D12_RESOURCE_FLAG_NONE, ..desc },
                D3D12_RESOURCE_STATE_COPY_DEST, None, &mut readback,
            ).unwrap();
            let readback = readback.unwrap();
            list.CopyBufferRegion(&readback, 0, &slice.parent, slice.offset, 16);
            list.Close().unwrap();
            queue.ExecuteCommandLists(&[Some(list.into())]);
            wait_for_queue(&queue).unwrap();
            dev.pc.GetDeviceRemovedReason().unwrap();
            let mut result = ptr::null_mut();
            readback.Map(0, Some(&D3D12_RANGE { Begin: 0, End: 16 }), Some(&mut result)).unwrap();
            assert_eq!(result.cast::<[u32; 4]>().read(), test);
            readback.Unmap(0, Some(&D3D12_RANGE::default()));
            com::release::<BufferSlice>(raw);
            drop(dev);
            assert_eq!(xmem::virtual_free(pool, 0, MEM_RELEASE.0), 1);
        }
    }

    #[test]
    #[ignore = "requires a Direct3D 12 adapter"]
    fn submits_a_timestamp_before_a_split_memory_wait() {
        use std::sync::atomic::{AtomicU64, Ordering};
        use windows::Win32::Graphics::Direct3D12::D3D12_COMMAND_LIST_TYPE_DIRECT;
        // SAFETY: Create and use a native queue/list on one device. The guest
        // marker pointer is aligned and lives through the fenced submission.
        unsafe {
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).unwrap();
            let device = device.unwrap();
            let direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
            let queue = device
                .CreateCommandQueue::<ID3D12CommandQueue>(&D3D12_COMMAND_QUEUE_DESC {
                    Type: direct,
                    ..Default::default()
                })
                .unwrap();
            let output = AtomicU64::new(0);
            let tail = AtomicU64::new(0);
            let list = CommandList {
                recording: Mutex::new(ListRecording::new(SegmentBackend::deferred(&device, 0, direct, None), None)),
                node_mask: 0,
                va_mappings: Arc::default(),
            };
            record_timestamp(&list, output.as_ptr() as usize).unwrap();
            split_at_wait(&list, ValueWait { address: output.as_ptr() as usize, reference: 1 }).unwrap();
            record_timestamp(&list, tail.as_ptr() as usize).unwrap();
            let list = list.into_com(None);
            assert_eq!(list_close(list), com::S_OK);
            let bytes = list.cast::<u8>();
            let cursor = bytes.add(0x18).cast::<u64>().read();
            let limit = bytes.add(0x30).cast::<u64>().read();
            assert_eq!((cursor, limit), (0, 0));
            // Write the same inline shadow range that the title updates.
            bytes.add(0x544).write_bytes(0x5a, 0x20);
            let queue = Object::create(queue_vtable(), CommandQueue { pc: queue, presenter: Mutex::new(None) });
            queue_execute(queue, 1, &list);
            assert_ne!(output.load(Ordering::Acquire), 0);
            assert!(tail.load(Ordering::Acquire) >= output.load(Ordering::Acquire));
            com::release_with_prefix::<CommandList, UnsafeCell<XboxListFields>>(list);
            com::release::<CommandQueue>(queue);
        }
    }

    #[test]
    #[ignore = "requires a Direct3D 12 adapter"]
    fn keeps_depth_bounds_across_a_split_memory_wait() {
        use std::sync::atomic::{AtomicU64, Ordering};
        use windows::Win32::Graphics::Direct3D12::D3D12_COMMAND_LIST_TYPE_DIRECT;
        // SAFETY: One device owns the queue and list. The wait value is
        // aligned and outlives the fenced submission.
        unsafe {
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).unwrap();
            let device = device.unwrap();
            let direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
            let queue = device
                .CreateCommandQueue::<ID3D12CommandQueue>(&D3D12_COMMAND_QUEUE_DESC { Type: direct, ..Default::default() })
                .unwrap();
            let ready = AtomicU64::new(1);
            let list = CommandList {
                recording: Mutex::new(ListRecording::new(SegmentBackend::deferred(&device, 0, direct, None), None)),
                node_mask: 0,
                va_mappings: Arc::default(),
            };
            let list = list.into_com(None);
            let value = &CommandListObject::get(list).value;
            // The title's default pair must not allocate native recording.
            list_set_depth_bounds(list, 0.0, 1.0);
            assert!(lock(&value.recording).active.backend.recording.get().is_none());
            list_set_depth_bounds(list, 0.25, 0.75);
            assert!(lock(&value.recording).depth_bounds == Some(DepthBounds { min: 0.25, max: 0.75 }));
            split_at_wait(value, ValueWait { address: ready.as_ptr() as usize, reference: 1 }).unwrap();
            assert!(lock(&value.recording).depth_bounds == Some(DepthBounds { min: 0.25, max: 0.75 }));
            list_set_depth_bounds(list, 0.0, 1.0);
            assert!(lock(&value.recording).depth_bounds.is_none());
            assert_eq!(list_close(list), com::S_OK);
            let queue = Object::create(queue_vtable(), CommandQueue { pc: queue, presenter: Mutex::new(None) });
            queue_execute(queue, 1, &list);
            assert_eq!(ready.load(Ordering::Acquire), 1);
            com::release_with_prefix::<CommandList, UnsafeCell<XboxListFields>>(list);
            com::release::<CommandQueue>(queue);
        }
    }

    #[test]
    #[ignore = "requires a Direct3D 12 adapter"]
    fn translates_root_views_and_replays_them_across_a_split() {
        use std::sync::atomic::AtomicU64;
        use windows::Win32::Graphics::Direct3D12::{
            D3D12SerializeRootSignature, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_HEAP_FLAG_NONE,
            D3D12_HEAP_PROPERTIES, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DESC,
            D3D12_RESOURCE_DIMENSION_BUFFER, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON, D3D12_ROOT_DESCRIPTOR, D3D12_ROOT_PARAMETER,
            D3D12_ROOT_PARAMETER_0, D3D12_ROOT_PARAMETER_TYPE_SRV, D3D12_ROOT_PARAMETER_TYPE_UAV,
            D3D12_ROOT_SIGNATURE_DESC, D3D12_SHADER_VISIBILITY_ALL, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D_ROOT_SIGNATURE_VERSION_1,
        };
        const XBOX_VA: u64 = 0x7_0000_0000;
        const SIZE: u64 = 0x10000;
        // SAFETY: One device owns every object. The wait value outlives the
        // fenced submission and the buffer is retained by the mapping.
        unsafe {
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).unwrap();
            let device = device.unwrap();
            let mut buffer: Option<ID3D12Resource> = None;
            device.CreateCommittedResource(
                &D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() },
                D3D12_HEAP_FLAG_NONE,
                &D3D12_RESOURCE_DESC {
                    Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                    Width: SIZE,
                    Height: 1,
                    DepthOrArraySize: 1,
                    MipLevels: 1,
                    SampleDesc: windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                    Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                    Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    ..Default::default()
                },
                D3D12_RESOURCE_STATE_COMMON,
                None,
                &mut buffer,
            ).unwrap();
            let buffer = buffer.unwrap();
            let gpu_va = buffer.GetGPUVirtualAddress();
            let root_param = |kind| D3D12_ROOT_PARAMETER {
                ParameterType: kind,
                Anonymous: D3D12_ROOT_PARAMETER_0 { Descriptor: D3D12_ROOT_DESCRIPTOR::default() },
                ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
            };
            let params = [root_param(D3D12_ROOT_PARAMETER_TYPE_SRV), root_param(D3D12_ROOT_PARAMETER_TYPE_UAV)];
            let mut blob = None;
            D3D12SerializeRootSignature(
                &D3D12_ROOT_SIGNATURE_DESC { NumParameters: 2, pParameters: params.as_ptr(), ..Default::default() },
                D3D_ROOT_SIGNATURE_VERSION_1, &mut blob, None,
            ).unwrap();
            let blob = blob.unwrap();
            let root: ID3D12RootSignature = device.CreateRootSignature(0,
                std::slice::from_raw_parts(blob.GetBufferPointer().cast::<u8>(), blob.GetBufferSize())).unwrap();
            let direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
            let queue = device
                .CreateCommandQueue::<ID3D12CommandQueue>(&D3D12_COMMAND_QUEUE_DESC { Type: direct, ..Default::default() })
                .unwrap();
            let mappings = Arc::new(Mutex::new(vec![GpuVaMapping { xbox_va: XBOX_VA, size: SIZE, gpu_va, resource: buffer }]));
            let list = CommandList {
                recording: Mutex::new(ListRecording::new(SegmentBackend::deferred(&device, 0, direct, None), None)),
                node_mask: 0,
                va_mappings: mappings,
            };
            let list = list.into_com(None);
            let value = &CommandListObject::get(list).value;
            list_set_graphics_root_signature(list, root.as_raw());
            list_set_graphics_root_srv(list, 0, XBOX_VA + 0x100);
            list_set_graphics_root_uav(list, 1, XBOX_VA + SIZE - 4);
            let natives = |value: &CommandList| lock(&value.recording).root_views.iter()
                .map(|view| (view.index, view.native)).collect::<Vec<_>>();
            assert_eq!(natives(value), [(0, Some(gpu_va + 0x100)), (1, Some(gpu_va + SIZE - 4))]);
            // The last dword ends the range, so one byte further is unmapped.
            list_set_graphics_root_uav(list, 1, XBOX_VA + SIZE - 3);
            assert_eq!(natives(value), [(0, Some(gpu_va + 0x100)), (1, None)]);
            list_set_graphics_root_uav(list, 1, 0);
            assert_eq!(natives(value), [(0, Some(gpu_va + 0x100)), (1, Some(0))]);
            // Rebinding the same signature keeps the arguments.
            list_set_graphics_root_signature(list, root.as_raw());
            assert_eq!(natives(value).len(), 2);
            let ready = AtomicU64::new(1);
            split_at_wait(value, ValueWait { address: ready.as_ptr() as usize, reference: 1 }).unwrap();
            assert_eq!(natives(value), [(0, Some(gpu_va + 0x100)), (1, Some(0))]);
            list_set_graphics_root_signature(list, ptr::null_mut());
            assert!(natives(value).is_empty());
            assert_eq!(list_close(list), com::S_OK);
            let queue = Object::create(queue_vtable(), CommandQueue { pc: queue, presenter: Mutex::new(None) });
            queue_execute(queue, 1, &list);
            com::release_with_prefix::<CommandList, UnsafeCell<XboxListFields>>(list);
            com::release::<CommandQueue>(queue);
        }
    }

    #[test]
    #[ignore = "requires a Direct3D 12 adapter"]
    fn refuses_cbvs_at_unaligned_shared_offsets() {
        use windows::Win32::Graphics::Direct3D12::D3D12_HEAP_TYPE_DEFAULT;
        const XBOX_VA: u64 = 0x7_1000_0000;
        // SAFETY: The buffer lives in the device's mapping list for the test.
        unsafe {
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).unwrap();
            let device = device.unwrap();
            let mut buffer: Option<ID3D12Resource> = None;
            device.CreateCommittedResource(
                &D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() },
                D3D12_HEAP_FLAGS(0),
                &D3D12_RESOURCE_DESC {
                    Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                    Width: 0x10000,
                    Height: 1,
                    DepthOrArraySize: 1,
                    MipLevels: 1,
                    SampleDesc: windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                    Layout: windows::Win32::Graphics::Direct3D12::D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                    ..Default::default()
                },
                windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_STATE_COMMON,
                None,
                &mut buffer,
            ).unwrap();
            let buffer = buffer.unwrap();
            let gpu_va = buffer.GetGPUVirtualAddress();
            let dev = Device {
                pc: device,
                params: [0; DEVICE_PARAMS_SIZE],
                va_mappings: Arc::new(Mutex::new(vec![GpuVaMapping { xbox_va: XBOX_VA, size: 0x10000, gpu_va, resource: buffer }])),
            };
            assert!(matches!(translate_or_upload_cbv(&dev, XBOX_VA + 0x100, 0x60),
                CbvTranslation::View(va, 0x100) if va == gpu_va + 0x100));
            assert!(matches!(translate_or_upload_cbv(&dev, XBOX_VA + 0x120, 0x60),
                CbvTranslation::Unaligned(va) if va == gpu_va + 0x120));
            assert!(matches!(translate_or_upload_cbv(&dev, 0, 0), CbvTranslation::View(0, 0)));
            // Slot 17 with the unaligned address leaves the device healthy.
            create_constant_buffer_view_on(&dev, XBOX_VA + 0x120, 0x60);
            assert!(dev.pc.GetDeviceRemovedReason().is_ok());
        }
    }

    /// Runs slot 17 against a host-owned Device into a CPU descriptor heap.
    unsafe fn create_constant_buffer_view_on(dev: &Device, location: u64, size: u32) {
        use windows::Win32::Graphics::Direct3D12::{D3D12_DESCRIPTOR_HEAP_DESC, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV};
        // SAFETY: The heap outlives the call and the Device is wrapped only
        // for the duration of the slot call.
        unsafe {
            let heap: ID3D12DescriptorHeap = dev.pc.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                NumDescriptors: 1,
                ..Default::default()
            }).unwrap();
            let object = Object::create(device_vtable(), Device {
                pc: dev.pc.clone(),
                params: [0; DEVICE_PARAMS_SIZE],
                va_mappings: Arc::new(Mutex::new(lock(&dev.va_mappings).iter().map(|m| GpuVaMapping {
                    xbox_va: m.xbox_va, size: m.size, gpu_va: m.gpu_va, resource: m.resource.clone(),
                }).collect())),
            });
            let desc = D3D12_CONSTANT_BUFFER_VIEW_DESC { BufferLocation: location, SizeInBytes: size };
            create_constant_buffer_view(object, &desc, heap.GetCPUDescriptorHandleForHeapStart().ptr);
            com::release::<Device>(object);
        }
    }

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
