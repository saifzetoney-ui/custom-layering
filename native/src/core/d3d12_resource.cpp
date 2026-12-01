// Resource creation and allocation queries on the Xbox device. Port of the
// resource slots of src/d3d12x.rs (25, 26, 27, 74, 108, 127, 133).
#include "core/d3d12_device.h"
#include "core/config.h"
#include "core/text.h"
#include "core/xmem.h"

#include <atomic>
#include <mutex>

namespace xc::d3d12x {

namespace {

// D3D12 requires a heap to outlive its placed resources; the heap is held as
// private data on the resource under this layer-private key.
constexpr GUID kBackingHeap = {0x9c7b65ef, 0xc0a1, 0x4fce, {0xaf, 0xa7, 0x05, 0x1a, 0xd5, 0xcf, 0x59, 0x6c}};

std::string desc_text(const D3D12_RESOURCE_DESC& d) {
    return std::format("{{dim {}, align {}, width {}, height {}, depth {}, mips {}, format {}, samples {}, layout {}, "
                       "flags {:#x}}}",
                       static_cast<int>(d.Dimension), d.Alignment, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels,
                       static_cast<int>(d.Format), d.SampleDesc.Count, static_cast<int>(d.Layout),
                       static_cast<std::uint32_t>(d.Flags));
}

constexpr GUID kBackingView = {0x3f1e2a77, 0x5b0c, 0x4e61, {0x9a, 0x3d, 0x71, 0x0e, 0x8c, 0x2f, 0x44, 0x19}};

using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

void* map_section_view(void* section, std::uint64_t offset, std::size_t bytes) {
    return XC_REAL("kernelbase.dll", "MapViewOfFile3", MapViewOfFile3Fn)(section, GetCurrentProcess(), nullptr, offset,
                                                                        bytes, 0, PAGE_READWRITE, nullptr, 0);
}

void unmap_section_view(void* view) {
    XC_REAL("kernelbase.dll", "UnmapViewOfFile2", UnmapViewOfFile2Fn)(GetCurrentProcess(), view, 0);
}

// Unmaps a section view when the heap holding it as private data dies.
class ViewOwner final : public IUnknown {
public:
    explicit ViewOwner(void* view) : view_(view) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid != __uuidof(IUnknown)) return *out = nullptr, E_NOINTERFACE;
        AddRef();
        *out = this;
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs_;
        if (left == 0) {
            unmap_section_view(view_);
            delete this;
        }
        return left;
    }

private:
    void* view_;
    std::atomic<ULONG> refs_{1};
};

// A buffer placed on the D3D12 heap opened over the xmem section that backs
// `address`, so CPU and GPU share the same bytes.
HRESULT placed_buffer(ID3D12Device* pc, std::uint64_t address, const D3D12_RESOURCE_DESC& desc,
                      ComPtr<ID3D12Resource>& out, std::string& error) {
    const auto allocation = pc->GetResourceAllocationInfo(0, 1, &desc);
    if (allocation.SizeInBytes == UINT64_MAX || allocation.Alignment == 0) {
        error = "host rejected the resource description";
        return E_INVALIDARG;
    }
    const auto backing = xmem::mapped_backing(static_cast<std::uintptr_t>(address),
                                              static_cast<std::size_t>(allocation.SizeInBytes));
    if (!backing) {
        error = "buffer needs contiguous shared backing";
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Device3> device3;
    HRESULT hr = pc->QueryInterface(IID_PPV_ARGS(&device3));
    if (FAILED(hr)) return error = "ID3D12Device3", hr;
    if (backing->offset % allocation.Alignment != 0) {
        error = "buffer backing offset fails host heap alignment";
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Heap> heap;
    UINT64 place_at = 0;
    if (config::get_bool("Memory", "ImportWholeSection", false)) {
        hr = device3->OpenExistingHeapFromFileMapping(backing->handle, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) return error = std::format("open xmem-backed heap: 0x{:08x}", static_cast<std::uint32_t>(hr)), hr;
        place_at = backing->offset;
    } else {
        // Map only this buffer's bytes of the section and import that view.
        // The title's own views alias the same pages. On drivers that keep
        // imported memory committed after the process exits, this bounds
        // the loss to the buffer instead of the whole section.
        const std::size_t bytes = static_cast<std::size_t>((allocation.SizeInBytes + 0xffff) & ~0xffffull);
        void* view = map_section_view(backing->handle, backing->offset, bytes);
        if (!view) return error = std::format("map {} bytes of the xmem section: os error {}", bytes, GetLastError()), E_OUTOFMEMORY;
        hr = device3->OpenExistingHeapFromAddress(view, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) {
            unmap_section_view(view);
            return error = std::format("open heap over a section view: 0x{:08x}", static_cast<std::uint32_t>(hr)), hr;
        }
        // The heap owns the view: it is unmapped when the heap is destroyed.
        ComPtr<IUnknown> owner;
        owner.Attach(new ViewOwner(view));
        hr = heap->SetPrivateDataInterface(kBackingView, owner.Get());
        if (FAILED(hr)) return error = std::format("retain section view: 0x{:08x}", static_cast<std::uint32_t>(hr)), hr;
    }
    // Imported heaps are shared across adapters on this D3D12 path.
    D3D12_RESOURCE_DESC placed = desc;
    placed.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    hr = pc->CreatePlacedResource(heap.Get(), place_at, &placed, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out));
    if (FAILED(hr))
        return error = std::format("place buffer on xmem-backed heap: 0x{:08x}", static_cast<std::uint32_t>(hr)), hr;
    hr = out->SetPrivateDataInterface(kBackingHeap, heap.Get());
    if (FAILED(hr)) return error = std::format("retain backing heap: 0x{:08x}", static_cast<std::uint32_t>(hr)), hr;
    return S_OK;
}

// Slice slots: Map returns the title's own CPU bytes.
HRESULT __stdcall slice_map(void* self, UINT subresource, const D3D12_RANGE*, void** out) {
    const auto& slice = com::Object<BufferSlice>::get(self).value;
    if (subresource != 0 || !is_readable_cpu_range(slice.xbox_va, static_cast<std::size_t>(slice.desc.Width)))
        return E_INVALIDARG;
    if (out) *out = reinterpret_cast<void*>(slice.xbox_va);
    return S_OK;
}

// The guest already owns a persistent CPU mapping for the shared heap.
void __stdcall slice_unmap(void*, UINT, const D3D12_RANGE*) {}

// GetDesc with (this, out), as the Rust layer maps it. Whether a title call
// site passes the buffer first, as device slots 25/26 do, is unconfirmed.
// FILL: find a title call to slice slot 10 with import-xrefs/dumpbin.
void __stdcall slice_desc(void* self, D3D12_RESOURCE_DESC* out) { *out = com::Object<BufferSlice>::get(self).value.desc; }

D3D12_GPU_VIRTUAL_ADDRESS __stdcall slice_gpu_address(void* self) {
    return com::Object<BufferSlice>::get(self).value.gpu_va;
}

const std::uintptr_t* buffer_slice_vtable() {
    static const std::uintptr_t* table = com::vtable<BufferSlice>(
        "ID3D12ResourceX buffer slice", 15,
        {{8, com::fn(&slice_map)}, {9, com::fn(&slice_unmap)}, {10, com::fn(&slice_desc)}, {11, com::fn(&slice_gpu_address)}});
    return table;
}

HRESULT create_buffer_slice(Device& dev, std::uint64_t address, const D3D12_RESOURCE_DESC& desc, void** out) {
    const std::uint64_t offset = address & 0xffff, base = address - offset;
    if (desc.Width > UINT64_MAX - offset - 0xffff) return E_INVALIDARG;
    D3D12_RESOURCE_DESC parent_desc = desc;
    parent_desc.Width = (offset + desc.Width + 0xffff) & ~0xffffull;
    ComPtr<ID3D12Resource> parent;
    std::uint64_t gpu_base = 0;
    std::string error;
    if (const HRESULT hr = shared_buffer_parent(dev, base, parent_desc, parent, gpu_base, error); FAILED(hr)) {
        eprintln("D3D12: slot 133 cannot share unaligned buffer at {:#x}: {}", address, error);
        return hr;
    }
    com::Iid iid;
    std::memcpy(iid.data(), &__uuidof(ID3D12Resource), 16);
    *out = com::Object<BufferSlice>::create_for(buffer_slice_vtable(), "ID3D12ResourceX buffer slice", iid,
                                                std::move(parent), desc, address, offset, gpu_base + offset);
    static std::once_flag logged;
    std::call_once(logged, [&] {
        eprintln("D3D12: created {}-byte shared buffer slice at offset {:#x}", desc.Width, offset);
    });
    return S_OK;
}

// Slot 133 (sites 0x141e8684c for buffers, 0x14193e2d4 for placed textures):
// address, D3D12_RESOURCE_DESC, initial layout (from 0x144dbffb0), optional
// D3D12_CLEAR_VALUE, REFIID and output slot.
HRESULT __stdcall create_buffer_at_address(void* self, std::uint64_t address, const D3D12_RESOURCE_DESC* desc,
                                           std::uint32_t initial_state, const D3D12_CLEAR_VALUE* clear, const GUID* iid,
                                           void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !iid) return E_POINTER;
    if (*iid != __uuidof(ID3D12Resource)) return E_NOINTERFACE;
    D3D12_RESOURCE_DESC value = *desc;
    if (value.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        // Textures at `address` are forwarded onto a default PC heap.
        const HRESULT hr = committed_resource(self, &heap, 0, desc, barrier_layout_to_state(initial_state), clear, iid, out);
        static const bool trace = config::get_bool("Debug", "TraceGraphicsTables", false);
        if (trace && SUCCEEDED(hr))
            eprintln("D3D12: placed texture at Xbox VA {:#x} native object {} native VA {:#x}: {}", address, *out,
                     static_cast<ID3D12Resource*>(*out)->GetGPUVirtualAddress(), desc_text(value));
        return hr;
    }
    if (value.Width == 0 || (initial_state != 0 && initial_state != UINT32_MAX) || clear ||
        (static_cast<std::uint32_t>(value.Flags) & ~0x20004u) != 0) {
        eprintln("D3D12: slot 133 unsupported description {}, state {:#x}", desc_text(value), initial_state);
        return E_INVALIDARG;
    }
    // 0x20000 is in the Xbox descriptor template at 0x14615c340. Keep
    // ALLOW_UNORDERED_ACCESS; the buffer starts in PC COMMON.
    value.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<std::uint32_t>(value.Flags) & ~0x20000u);
    Device& dev = device(self);
    if (address % 0x10000 != 0) return create_buffer_slice(dev, address, value, out);
    ComPtr<ID3D12Resource> resource;
    std::string error;
    if (const HRESULT hr = placed_buffer(dev.pc.Get(), address, value, resource, error); FAILED(hr)) {
        eprintln("D3D12: slot 133 at Xbox VA {:#x} ({}, initial {:#x}): {}", address, desc_text(value), initial_state,
                 error);
        return hr;
    }
    const auto gpu_va = resource->GetGPUVirtualAddress();
    {
        std::lock_guard guard(dev.va_mappings->lock);
        dev.va_mappings->entries.push_back({address, value.Width, gpu_va, resource});
    }
    *out = resource.Detach();
    eprintln("D3D12: slot 133 created a placed buffer at Xbox VA {:#x} ({} bytes)", address, value.Width);
    return S_OK;
}

// Slot 26, GetCustomHeapProperties(nodeMask, heapType). GTA VI calls it with
// rcx = the 20-byte result buffer and rdx = the device, the vtable read
// through rdx (site 0x14247870d), for heap types 1, 2 and 3; rax = buffer.
D3D12_HEAP_PROPERTIES* __stdcall custom_heap_properties(D3D12_HEAP_PROPERTIES* out, void* self, UINT node_mask,
                                                        std::int32_t heap_type) {
    const auto properties = device(self).pc->GetCustomHeapProperties(node_mask, static_cast<D3D12_HEAP_TYPE>(heap_type));
    if (out) *out = properties;
    return out;
}

D3D12_RESOURCE_ALLOCATION_INFO allocation_info(void* self, UINT mask, UINT count, const D3D12_RESOURCE_DESC* descs,
                                               D3D12_RESOURCE_ALLOCATION_INFO1* infos1, bool info1) {
    if (count == 0 || !descs) return {UINT64_MAX, 0};
    std::vector<D3D12_RESOURCE_DESC> sanitized(descs, descs + count);
    for (auto& d : sanitized) sanitize_resource_desc(d);
    ID3D12Device* pc = device(self).pc.Get();
    D3D12_RESOURCE_ALLOCATION_INFO info;
    ComPtr<ID3D12Device4> device4;
    if (info1 && SUCCEEDED(pc->QueryInterface(IID_PPV_ARGS(&device4))))
        info = device4->GetResourceAllocationInfo1(mask, count, sanitized.data(), infos1);
    else
        info = pc->GetResourceAllocationInfo(mask, count, sanitized.data());
    if (!info1 && info.SizeInBytes == UINT64_MAX) {
        static std::once_flag logged;
        std::call_once(logged, [&] {
            eprintln("D3D12: slot 25 invalid allocation, mask {:#x}, original {}, host {}", mask, desc_text(descs[0]),
                     desc_text(sanitized[0]));
        });
    }
    return info;
}

// Slot 25, GetResourceAllocationInfo(visibleMask, numDescs, descs): the same
// struct-return ABI as slot 26 (rcx = out, rdx = this, r8d, r9d, [rsp+20h];
// sites 0x14034413f / 0x140344182). Xbox tiling layouts (0x105 at
// 0x1403440f7) and high Xbox flags are normalized before forwarding.
D3D12_RESOURCE_ALLOCATION_INFO* __stdcall resource_allocation_info(D3D12_RESOURCE_ALLOCATION_INFO* out, void* self,
                                                                   UINT mask, UINT count,
                                                                   const D3D12_RESOURCE_DESC* descs) {
    const auto info = allocation_info(self, mask, count, descs, nullptr, false);
    if (out) *out = info;
    return out;
}

// Slot 108, GetResourceAllocationInfo1 (site 0x140abfe07): slot 25's ABI plus
// the info1 array at [rsp+28h].
D3D12_RESOURCE_ALLOCATION_INFO* __stdcall resource_allocation_info1(D3D12_RESOURCE_ALLOCATION_INFO* out, void* self,
                                                                    UINT mask, UINT count,
                                                                    const D3D12_RESOURCE_DESC* descs,
                                                                    D3D12_RESOURCE_ALLOCATION_INFO1* infos1) {
    const auto info = allocation_info(self, mask, count, descs, infos1, true);
    if (out) *out = info;
    return out;
}

// Slot 27, CreateCommittedResource (site 0x142481bce).
HRESULT __stdcall create_committed_resource(void* self, const D3D12_HEAP_PROPERTIES* heap, std::int32_t heap_flags,
                                            const D3D12_RESOURCE_DESC* desc, std::uint32_t initial_state,
                                            const D3D12_CLEAR_VALUE* clear, const GUID* iid, void** out) {
    const auto state = initial_state == UINT32_MAX ? D3D12_RESOURCE_STATE_COMMON
                                                   : static_cast<D3D12_RESOURCE_STATES>(initial_state);
    return committed_resource(self, heap, heap_flags, desc, state, clear, iid, out);
}

// Slot 127, Xbox CreateCommittedResource3-shaped call (site 0x14193e1b4):
// (heapProps, heapFlags, desc, initialLayout, clearValue, protectedSession,
// numCastableFormats, castableFormats, riid, out).
HRESULT __stdcall create_committed_resource_x(void* self, const D3D12_HEAP_PROPERTIES* heap, std::int32_t heap_flags,
                                              const D3D12_RESOURCE_DESC* desc, std::uint32_t initial_layout,
                                              const D3D12_CLEAR_VALUE* clear, void*, UINT, const void*,
                                              const GUID* iid, void** out) {
    return committed_resource(self, heap, heap_flags, desc, barrier_layout_to_state(initial_layout), clear, iid, out);
}

// Slot 74 (site 0x141e6c2bb): (va, page_count, out_gpu_va), called right after
// XMemVirtualAlloc + XMemMapPhysicalPages to register a GPU VA range for the
// physical pool. Xbox VAs are CPU VAs here: *out = va.
// FILL: confirm the GDK method name and whether *out is a GPU VA or a handle.
HRESULT __stdcall register_virtual_memory_x(void*, std::uint64_t va, std::uint32_t page_count, std::uint64_t* out) {
    if (va == 0 || page_count == 0) return E_INVALIDARG;
    if (out) *out = va;
    eprintln("D3D12: slot 74 registered GPU VA {:#x} ({} pages)", va, page_count);
    return S_OK;
}

}  // namespace

const BufferSlice* buffer_slice(void* resource) {
    if (!resource || *static_cast<const std::uintptr_t* const*>(resource) != buffer_slice_vtable()) return nullptr;
    return &com::Object<BufferSlice>::get(resource).value;
}

HRESULT shared_buffer_parent(Device& dev, std::uint64_t base, const D3D12_RESOURCE_DESC& desc,
                             ComPtr<ID3D12Resource>& parent, std::uint64_t& gpu_base, std::string& error) {
    std::lock_guard guard(dev.va_mappings->lock);
    for (const auto& mapping : dev.va_mappings->entries) {
        if (mapping.xbox_va != base || mapping.size != desc.Width) continue;
        if ((mapping.resource->GetDesc().Flags & desc.Flags) != desc.Flags) continue;
        parent = mapping.resource;
        gpu_base = mapping.gpu_va;
        return S_OK;
    }
    const HRESULT hr = placed_buffer(dev.pc.Get(), base, desc, parent, error);
    if (FAILED(hr)) return hr;
    gpu_base = parent->GetGPUVirtualAddress();
    dev.va_mappings->entries.push_back({base, desc.Width, gpu_base, parent});
    return S_OK;
}

void sanitize_resource_desc(D3D12_RESOURCE_DESC& desc) {
    if (static_cast<int>(desc.Layout) >= 4) desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    auto flags = static_cast<std::uint32_t>(desc.Flags) & 0xffff;
    // At 0x140344182 the Xbox depth texture carries both bits; the PC runtime
    // rejects UAV access on a depth-stencil allocation.
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) flags &= ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
}

D3D12_RESOURCE_STATES barrier_layout_to_state(std::uint32_t layout) {
    switch (layout) {
        case 1: case 0x11: case 0x19: return D3D12_RESOURCE_STATE_GENERIC_READ;
        case 2: return D3D12_RESOURCE_STATE_RENDER_TARGET;
        case 3: case 0x12: case 0x1a: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        case 4: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
        case 5: return D3D12_RESOURCE_STATE_DEPTH_READ;
        case 6: case 0x13: case 0x1b:
            return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        case 7: case 0x14: case 0x1c: return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case 8: case 0x15: case 0x1d: return D3D12_RESOURCE_STATE_COPY_DEST;
        case 9: return D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        case 10: return D3D12_RESOURCE_STATE_RESOLVE_DEST;
        default: return D3D12_RESOURCE_STATE_COMMON;  // UINT32_MAX, 0, 0x10, 0x18 and unknown
    }
}

std::int32_t committed_resource(void* self, const D3D12_HEAP_PROPERTIES* heap, std::int32_t heap_flags,
                                const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                const D3D12_CLEAR_VALUE* clear, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!heap || !desc || !iid) return E_POINTER;
    if (*iid != __uuidof(ID3D12Resource)) return E_NOINTERFACE;
    D3D12_RESOURCE_DESC value = *desc;
    sanitize_resource_desc(value);
    // PC rejects HEAP_FLAG_ALLOW_DISPLAY (0x8) without display backing; strip
    // it and any Xbox-only high heap bits.
    const auto flags = static_cast<D3D12_HEAP_FLAGS>(heap_flags & ~0x8 & 0xffff);
    ID3D12Device* pc = device(self).pc.Get();
    ID3D12Resource* resource = nullptr;
    const HRESULT hr = pc->CreateCommittedResource(heap, flags, &value, state, clear, IID_PPV_ARGS(&resource));
    check_health(pc, "committed_resource");
    if (FAILED(hr)) {
        eprintln("D3D12: CreateCommittedResource failed (heap {}, flags {:#x}, desc {}, clear {}, state {:#x}): "
                 "0x{:08x}",
                 static_cast<int>(heap->Type), heap_flags, desc_text(value), clear != nullptr,
                 static_cast<std::uint32_t>(state), static_cast<std::uint32_t>(hr));
        return hr;
    }
    *out = resource;
    return S_OK;
}

Slots resource_slots() {
    return {
        {25, com::fn(&resource_allocation_info)},
        {26, com::fn(&custom_heap_properties)},
        {27, com::fn(&create_committed_resource)},
        {74, com::fn(&register_virtual_memory_x)},
        {108, com::fn(&resource_allocation_info1)},
        {127, com::fn(&create_committed_resource_x)},
        {133, com::fn(&create_buffer_at_address)},
    };
}

}  // namespace xc::d3d12x
