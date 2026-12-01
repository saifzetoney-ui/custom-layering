// Descriptor heaps, root signatures, views, samplers, query heaps and
// command signatures on the Xbox device. Port of those sections of
// src/d3d12x.rs.
#include "core/d3d12_device.h"
#include "core/config.h"
#include "core/d3d12_translate.h"
#include "core/crash.h"
#include "core/text.h"
#include "core/traps.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>

namespace xc::d3d12x {

namespace {

constexpr std::size_t kDescriptorHeapSlots = 16;
// PC D3D12 requires CBV addresses at D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT.
constexpr std::uint64_t kCbvAlignment = 256;

// Stops the run without running exit handlers: the game shares the CRT and
// its atexit handlers would run more title code (see traps::terminate).
[[noreturn]] void fatal() { traps::terminate(); }

// ---- Descriptor heaps ------------------------------------------------------------

// Heap slots 9 and 10 match PC numbering: Get{CPU,GPU}DescriptorHandleForHeapStart,
// called at 0x141cf3358 and 0x141cf3392 with rcx = heap and the 8-byte handle
// returned directly in rax.
std::size_t __stdcall heap_cpu_handle_start(void* self) {
    return com::Object<DescriptorHeap>::get(self).value.cpu;
}
std::uint64_t __stdcall heap_gpu_handle_start(void* self) {
    return com::Object<DescriptorHeap>::get(self).value.pc->GetGPUDescriptorHandleForHeapStart().ptr;
}

const std::uintptr_t* descriptor_heap_vtable() {
    static const std::uintptr_t* table = com::vtable<DescriptorHeap>(
        "ID3D12DescriptorHeapX", kDescriptorHeapSlots,
        {{9, com::fn(&heap_cpu_handle_start)}, {10, com::fn(&heap_gpu_handle_start)}});
    return table;
}

// Slot 14, CreateDescriptorHeap(D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)
// (site 0x141cf32fa, IID 8efb471d-616c-4f49-90f7-127bb763fa51).
HRESULT __stdcall create_descriptor_heap(void* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc, const void* iid, void** out) {
    if (!desc || !out) return E_POINTER;
    ComPtr<ID3D12DescriptorHeap> heap;
    if (const HRESULT hr = device(self).pc->CreateDescriptorHeap(desc, IID_PPV_ARGS(&heap)); FAILED(hr)) return hr;
    std::uint64_t xbox_cpu_base = 0;
    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        const auto callers = crash::callers(0, 3);
        std::uint64_t words[2]{};
        // 0x141cf32fa passes the Xbox extension containing the caller's
        // descriptor memory and its size. Other callers may pass a PC desc.
        if (!callers.empty() && callers[0].starts_with("image+0x1cf32fd ")) {
            std::memcpy(words, desc + 1, sizeof words);
            const auto bytes = std::uint64_t{desc->NumDescriptors} * device(self).pc->GetDescriptorHandleIncrementSize(desc->Type);
            // The console backing spans independently mapped physical pages.
            // We only use its numeric base to recover the table index.
            if (words[0] && words[1] == bytes) xbox_cpu_base = words[0];
        }
    }
    const auto cpu = heap_created(device(self), heap.Get(), *desc, xbox_cpu_base);
    *out = com::Object<DescriptorHeap>::create_for(descriptor_heap_vtable(), "ID3D12DescriptorHeapX",
                                                   com::read_iid(iid), std::move(heap), cpu);
    return S_OK;
}

// ---- Root signatures ---------------------------------------------------------------

// Root parameter types per native root signature, keyed by interface pointer.
// Root arguments are validated against these before they reach the driver,
// which removes the device on a type mismatch.
std::mutex g_root_lock;
std::map<std::uintptr_t, std::vector<D3D12_ROOT_PARAMETER_TYPE>> g_root_types;

void record_root_parameters(ID3D12RootSignature* root, const void* blob, std::size_t size) {
    ComPtr<ID3D12RootSignatureDeserializer> deserializer;
    const D3D12_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (SUCCEEDED(D3D12CreateRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&deserializer))))
        desc = deserializer->GetRootSignatureDesc();
    if (!desc) {
        eprintln("D3D12: could not read root parameters of a created root signature");
        return;
    }
    std::vector<D3D12_ROOT_PARAMETER_TYPE> types;
    for (UINT i = 0; i < desc->NumParameters; ++i) types.push_back(desc->pParameters[i].ParameterType);
    std::lock_guard guard(g_root_lock);
    g_root_types[reinterpret_cast<std::uintptr_t>(root)] = std::move(types);
}

// Slot 16, CreateRootSignature(UINT nodeMask, const void* blob, SIZE_T
// blobLength, REFIID, void**) (site 0x140fa0b34).
HRESULT __stdcall create_root_signature(void* self, UINT node_mask, const void* blob, std::size_t size, const GUID* iid,
                                        void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!blob || !iid) return E_POINTER;
    if (*iid != __uuidof(ID3D12RootSignature)) return E_NOINTERFACE;
    ID3D12Device* pc = device(self).pc.Get();
    if (const HRESULT removed = pc->GetDeviceRemovedReason(); FAILED(removed)) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            eprintln("D3D12: device ALREADY removed before CreateRootSignature: 0x{:08x}",
                     static_cast<std::uint32_t>(removed));
    }
    ID3D12RootSignature* root = nullptr;
    const HRESULT hr = pc->CreateRootSignature(node_mask, blob, size, IID_PPV_ARGS(&root));
    if (FAILED(hr)) {
        static std::atomic<int> count{0};
        if (count.fetch_add(1) < 5)
            eprintln("D3D12: CreateRootSignature failed (node_mask={:#x}, len={:#x}): 0x{:08x} (removed=0x{:08x})",
                     node_mask, size, static_cast<std::uint32_t>(hr),
                     static_cast<std::uint32_t>(pc->GetDeviceRemovedReason()));
        return hr;
    }
    check_health(pc, "create_root_signature ok");
    record_root_parameters(root, blob, size);
    *out = root;
    return S_OK;
}

// ---- Constant buffer views -------------------------------------------------------

struct CbvTranslation {
    enum Kind { View, Unbacked, Unaligned } kind;
    std::uint64_t gpu_va = 0;
    UINT size = 0;
};

// Snapshot of title memory no range covers, as an upload buffer registered
// like a placed buffer (the earlier behaviour for unmapped readable memory).
std::optional<std::uint64_t> upload_cbv(Device& dev, std::uint64_t location, UINT size, UINT aligned) {
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, aligned, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> resource;
    if (FAILED(dev.pc->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&resource))))
        return std::nullopt;
    void* mapped = nullptr;
    if (SUCCEEDED(resource->Map(0, nullptr, &mapped)) && mapped) {
        std::memset(mapped, 0, aligned);
        std::memcpy(mapped, reinterpret_cast<const void*>(location), size);
        resource->Unmap(0, nullptr);
    }
    const std::uint64_t gpu_va = resource->GetGPUVirtualAddress();
    std::lock_guard guard(dev.va_mappings->lock);
    dev.va_mappings->entries.push_back({location, aligned, gpu_va, std::move(resource)});
    return gpu_va;
}

// Title CBVs may start at 16-byte offsets (0x2118cd6ff20 from slot 17 at
// 0x14247927a). PC drivers remove the device on an unaligned CBV, and a
// snapshot would freeze memory the title keeps writing. The translated raw
// view uses the exact range, including for a view at the end of a buffer.
CbvTranslation translate_or_upload_cbv(Device& dev, std::uint64_t location, UINT size) {
    if (location == 0 || size == 0) return {CbvTranslation::View, 0, 0};
    constexpr UINT max_size = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
    const UINT aligned = size <= max_size ? (size + 255) & ~255u : 0;
    {
        std::lock_guard guard(dev.va_mappings->lock);
        for (const auto& mapping : dev.va_mappings->entries) {
            if (const auto gpu_va = mapping.translate(location, size)) {
                if (aligned && *gpu_va % kCbvAlignment == 0 && mapping.translate(location, aligned))
                    return {CbvTranslation::View, *gpu_va, aligned};
                return {CbvTranslation::Unaligned, *gpu_va, 0};
            }
        }
    }
    if (!aligned || !is_readable_cpu_range(location, size)) return {CbvTranslation::Unbacked};
    if (const auto gpu_va = upload_cbv(dev, location, size, aligned)) return {CbvTranslation::View, *gpu_va, aligned};
    return {CbvTranslation::Unbacked};
}

// Slot 17, CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC*,
// D3D12_CPU_DESCRIPTOR_HANDLE) (site 0x14247927a: the title skips its inline
// RDNA2 write and takes this path when [device+0x18] != 0).
void __stdcall create_constant_buffer_view(void* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, std::size_t dest) {
    Device& dev = device(self);
    std::optional<D3D12_CONSTANT_BUFFER_VIEW_DESC> translated;
    std::optional<D3D12_CONSTANT_BUFFER_VIEW_DESC> raw;
    if (desc) {
        const auto result = translate_or_upload_cbv(dev, desc->BufferLocation, desc->SizeInBytes);
        switch (result.kind) {
            case CbvTranslation::View:
                if (result.gpu_va) {
                    translated = D3D12_CONSTANT_BUFFER_VIEW_DESC{result.gpu_va, result.size};
                    raw = D3D12_CONSTANT_BUFFER_VIEW_DESC{result.gpu_va, desc->SizeInBytes};
                }
                break;
            case CbvTranslation::Unaligned: {
                raw = D3D12_CONSTANT_BUFFER_VIEW_DESC{result.gpu_va, desc->SizeInBytes};
                static std::atomic<std::uint32_t> count{0};
                const std::uint32_t n = count.fetch_add(1);
                if (n < 8 || (n & (n - 1)) == 0)
                    eprintln("D3D12: CBV at Xbox VA {:#x} ({:#x} bytes) requires a raw view at GPU VA {:#x} (#{})",
                             desc->BufferLocation, desc->SizeInBytes, result.gpu_va, n + 1);
                break;
            }
            case CbvTranslation::Unbacked:
                eprintln("D3D12: CBV at unbacked Xbox VA {:#x} ({:#x} bytes) -> null CBV", desc->BufferLocation,
                         desc->SizeInBytes);
                break;
        }
    }
    dev.pc->CreateConstantBufferView(translated ? &*translated : nullptr, {native_cpu_descriptor(dest)});
    // Translated shaders read constant buffers through raw views, which have
    // no 256-byte placement rule: an unaligned CBV is still shadowed.
    shadow_cbv(dev, raw ? &*raw : nullptr, dest);
    check_health(dev.pc.Get(), "create_constant_buffer_view");
}

// ---- Shader resource and unordered access views ----------------------------------

// Bytes per element of a buffer view: the stride of a structured view, or the
// format's size for a typed or raw one.
std::optional<std::uint64_t> view_element_bytes(std::uint32_t stride, std::int32_t format) {
    if (stride != 0 && format == 0) return stride;
    if (stride == 0 && ((format >= 1 && format <= 45) || (format >= 48 && format <= 65)))
        return dxgi_format_block(static_cast<std::uint32_t>(format)).second;
    return std::nullopt;
}

// A buffer view of a slice is rewritten onto a parent buffer. The slice's own
// parent starts at the 64 KiB page holding it; when the slice's offset there
// is not a whole number of elements (a 48-byte structured view at offset
// 0xb950, seen in GTA VI), a parent starting j pages earlier is used, since
// the offset grows by 0x10000 per page: the first j that makes it divisible
// by the element size, if those pages are backed contiguously too.
template <class ViewDesc>
ID3D12Resource* rewrite_for_slice(Device& dev, const BufferSlice& slice, ViewDesc& desc, bool is_buffer,
                                  const char* what) {
    if (!is_buffer) {
        eprintln("D3D12: non-buffer {} for a buffer slice", what);
        fatal();
    }
    auto& buffer = desc.Buffer;
    const auto format = static_cast<std::int32_t>(desc.Format);
    if (const auto first = view_first_element(slice.offset, slice.desc.Width, buffer.FirstElement, buffer.NumElements,
                                              buffer.StructureByteStride, format)) {
        buffer.FirstElement = *first;
        return slice.parent.Get();
    }
    const auto bytes = view_element_bytes(buffer.StructureByteStride, format);
    const std::uint64_t elements = buffer.FirstElement + buffer.NumElements;
    if (bytes && elements * *bytes <= slice.desc.Width) {
        const std::uint64_t page_base = slice.xbox_va - slice.offset;
        for (std::uint64_t pages = 1; pages <= std::min<std::uint64_t>(*bytes, 64) && pages * 0x10000 <= page_base; ++pages) {
            const std::uint64_t offset = slice.offset + pages * 0x10000;
            if (offset % *bytes != 0) continue;
            D3D12_RESOURCE_DESC parent_desc = slice.desc;
            parent_desc.Width = (offset + elements * *bytes + 0xffff) & ~0xffffull;
            ComPtr<ID3D12Resource> parent;
            std::uint64_t gpu_base = 0;
            std::string reason;
            if (FAILED(shared_buffer_parent(dev, page_base - pages * 0x10000, parent_desc, parent, gpu_base, reason)))
                continue;  // those pages are not contiguous with the slice's
            buffer.FirstElement += offset / *bytes;
            // The parent stays registered in the device's mappings.
            return parent.Get();
        }
    }
    eprintln("D3D12: slice {} does not fit an aligned parent buffer (slice offset {:#x}, width {}; view first {}, "
             "count {}, stride {}, format {})",
             what, slice.offset, slice.desc.Width, buffer.FirstElement, buffer.NumElements, buffer.StructureByteStride,
             format);
    fatal();
}

// Slot 18, CreateShaderResourceView(resource, desc, handle) (site 0x140164efb).
void __stdcall create_shader_resource_view(void* self, void* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                           std::size_t dest) {
    ID3D12Resource* native = static_cast<ID3D12Resource*>(resource);
    D3D12_SHADER_RESOURCE_VIEW_DESC adjusted;
    if (const BufferSlice* slice = buffer_slice(resource)) {
        if (!desc) {
            eprintln("D3D12: a buffer slice SRV requires an explicit description");
            fatal();
        }
        adjusted = *desc;
        native = rewrite_for_slice(device(self), *slice, adjusted, adjusted.ViewDimension == D3D12_SRV_DIMENSION_BUFFER, "SRV");
        desc = &adjusted;
    }
    ID3D12Device* pc = device(self).pc.Get();
    pc->CreateShaderResourceView(native, desc, {native_cpu_descriptor(dest)});
    shadow_srv(device(self), native, desc, dest);
    check_health(pc, "create_shader_resource_view");
}

// Slot 19, CreateUnorderedAccessView(resource, counter, desc, handle) (site 0x141647610).
void __stdcall create_unordered_access_view(void* self, void* resource, void* counter,
                                            const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, std::size_t dest) {
    if (buffer_slice(counter)) {
        eprintln("D3D12: unaligned UAV counter resources are unsupported");
        fatal();
    }
    ID3D12Resource* native = static_cast<ID3D12Resource*>(resource);
    D3D12_UNORDERED_ACCESS_VIEW_DESC adjusted;
    if (const BufferSlice* slice = buffer_slice(resource)) {
        if (!desc) {
            eprintln("D3D12: buffer slice UAV needs a description and a native counter");
            fatal();
        }
        adjusted = *desc;
        native = rewrite_for_slice(device(self), *slice, adjusted, adjusted.ViewDimension == D3D12_UAV_DIMENSION_BUFFER, "UAV");
        desc = &adjusted;
    }
    ID3D12Device* pc = device(self).pc.Get();
    pc->CreateUnorderedAccessView(native, static_cast<ID3D12Resource*>(counter), desc, {native_cpu_descriptor(dest)});
    shadow_uav(device(self), native, desc, dest);
    check_health(pc, "create_unordered_access_view");
}

// Formats of render target and depth-stencil views, by CPU handle, for
// translated pipelines made at draw time.
std::mutex g_target_lock;
std::map<std::size_t, TargetFormat> g_targets;

void remember_target(std::size_t handle, ID3D12Resource* resource, DXGI_FORMAT format) {
    TargetFormat f{format, 1};
    if (resource) {
        const auto desc = resource->GetDesc();
        if (f.format == DXGI_FORMAT_UNKNOWN) f.format = desc.Format;
        f.samples = desc.SampleDesc.Count;
        f.resource_id = reinterpret_cast<std::uintptr_t>(resource);
    }
    std::lock_guard guard(g_target_lock);
    g_targets[handle] = f;
}

// Slot 20, CreateRenderTargetView(resource, desc, handle) (site 0x140cc29e4).
void __stdcall create_render_target_view(void* self, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                         std::size_t dest) {
    ID3D12Device* pc = device(self).pc.Get();
    pc->CreateRenderTargetView(resource, desc, {dest});
    remember_target(dest, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN);
    check_health(pc, "create_render_target_view");
}

// Slot 21, CreateDepthStencilView(resource, desc, handle) (site 0x1414a69e2).
void __stdcall create_depth_stencil_view(void* self, ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                         std::size_t dest) {
    device(self).pc->CreateDepthStencilView(resource, desc, {dest});
    remember_target(dest, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN);
}

// Slot 24, CopyDescriptorsSimple(count, destStart, srcStart, heapType) (site 0x144ecc87e).
void __stdcall copy_descriptors_simple(void* self, UINT count, std::size_t dest, std::size_t source, std::int32_t type) {
    ID3D12Device* pc = device(self).pc.Get();
    pc->CopyDescriptorsSimple(count, {native_cpu_descriptor(dest)}, {native_cpu_descriptor(source)},
                              static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type));
    shadow_copy(device(self), count, dest, source, static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type));
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        const UINT step = pc->GetDescriptorHandleIncrementSize(static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type));
        std::lock_guard guard(g_target_lock);
        for (UINT i = 0; i < count; ++i)
            if (const auto f = g_targets.find(source + std::size_t{i} * step); f != g_targets.end()) g_targets[dest + std::size_t{i} * step] = f->second;
    }
    check_health(pc, "copy_descriptors_simple");
}

// Slot 70, CreateShaderResourceViewX(const D3D12_RESOURCE_DESC*, const
// D3D12XBOX_PLACED_SRV_DESC*, handle) (site 0x144ecc81b). The placed SRV
// description is a 40-byte D3D12_SHADER_RESOURCE_VIEW_DESC followed by the
// 8-byte GPU virtual address at +0x28 (site 0x145bdba63).
void __stdcall create_shader_resource_view_x(void* self, const D3D12_RESOURCE_DESC* resource_desc,
                                             const std::uint8_t* desc, std::size_t dest) {
    if (!resource_desc || !desc) return;
    D3D12_RESOURCE_DESC res = *resource_desc;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv;
    std::memcpy(&srv, desc, sizeof srv);
    const std::uint64_t gpu_va = read64(desc + 0x28);
    sanitize_resource_desc(res);
    Device& dev = device(self);
    ComPtr<ID3D12Resource> parent;
    std::string reason = "no compatible shared buffer view";
    if (gpu_va != 0 && res.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const std::uint64_t page_offset = gpu_va & 0xffff;
        const auto first = view_first_element(page_offset, res.Width, srv.Buffer.FirstElement, srv.Buffer.NumElements,
                                              srv.Buffer.StructureByteStride, static_cast<std::int32_t>(srv.Format));
        if (first && res.Width <= UINT64_MAX - page_offset - 0xffff) {
            res.Width = (page_offset + res.Width + 0xffff) & ~0xffffull;
            srv.Buffer.FirstElement = *first;
            std::uint64_t gpu_base = 0;
            if (FAILED(shared_buffer_parent(dev, gpu_va - page_offset, res, parent, gpu_base, reason))) parent.Reset();
        }
    }
    if (parent) {
        // The parent is retained by the device's mappings through descriptor use.
        dev.pc->CreateShaderResourceView(parent.Get(), &srv, {native_cpu_descriptor(dest)});
        shadow_srv(dev, parent.Get(), &srv, dest);
    } else {
        if (gpu_va != 0) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 8) eprintln("D3D12: slot 70 null SRV at Xbox VA {:#x}: {}", gpu_va, reason);
        }
        // A null descriptor for a resource that cannot be bound.
        dev.pc->CreateShaderResourceView(nullptr, &srv, {native_cpu_descriptor(dest)});
        shadow_srv(dev, nullptr, &srv, dest);
    }
    check_health(dev.pc.Get(), "slot 70 SRV");
}

// ---- Samplers, query heaps, command signatures ----------------------------------

// Slot 61, CreateSamplerX(const D3D12XBOX_SAMPLER_DESC*, handle) (site
// 0x1412b9818). Layout decoded from the builder at 0x1412b96b0: +0x04 min,
// +0x08 mag, +0x0c mip (1/2), +0x14 reduction (0..3), +0x18..+0x20
// AddressU/V/W, +0x24/+0x28 Min/MaxLOD, +0x30 MipLODBias, +0x34
// MaxAnisotropy, +0x40 ComparisonFunc, +0x44 BorderColor[4].
void __stdcall create_sampler_x(void* self, const std::uint8_t* desc, std::size_t dest) {
    if (!desc) return;
    const auto u32 = [&](std::size_t at) { return read32(desc + at); };
    const auto f32 = [&](std::size_t at) {
        float value;
        std::memcpy(&value, desc + at, 4);
        return value;
    };
    const auto bit = [](std::uint32_t v) { return v >= 2 ? 1 : 0; };
    const std::uint32_t min_f = u32(0x04), mag_f = u32(0x08), mip_f = u32(0x0c), max_aniso = u32(0x34);
    const int reduction = static_cast<int>(u32(0x14) & 3);
    const int basic = (bit(min_f) && bit(mag_f) && bit(mip_f) && max_aniso > 1)
                          ? 0x55
                          : (bit(min_f) << 4) | (bit(mag_f) << 2) | bit(mip_f);
    const auto address = [&](std::size_t at) {
        const auto v = static_cast<std::int32_t>(u32(at));
        return static_cast<D3D12_TEXTURE_ADDRESS_MODE>(v >= 1 && v <= 5 ? v : 1);
    };
    const auto compare = static_cast<std::int32_t>(u32(0x40));
    D3D12_SAMPLER_DESC pc_desc{};
    pc_desc.Filter = static_cast<D3D12_FILTER>(basic | (reduction << 7));
    pc_desc.AddressU = address(0x18);
    pc_desc.AddressV = address(0x1c);
    pc_desc.AddressW = address(0x20);
    pc_desc.MipLODBias = f32(0x30);
    pc_desc.MaxAnisotropy = std::clamp<std::uint32_t>(max_aniso, 1, 16);
    pc_desc.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(compare >= 1 && compare <= 8 ? compare : 1);
    for (int i = 0; i < 4; ++i) pc_desc.BorderColor[i] = f32(0x44 + 4 * i);
    pc_desc.MinLOD = f32(0x24);
    pc_desc.MaxLOD = f32(0x28);
    ID3D12Device* pc = device(self).pc.Get();
    pc->CreateSampler(&pc_desc, {dest});
    check_health(pc, "create_sampler_x");
}

// Slot 39, CreateQueryHeap(D3D12_QUERY_HEAP_DESC*, REFIID, void**) (site
// 0x142481b2b, IID 0d9658ae-ed45-469e-a61d-970ec583cab4).
HRESULT __stdcall create_query_heap(void* self, const D3D12_QUERY_HEAP_DESC* desc, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !iid) return E_POINTER;
    if (*iid != __uuidof(ID3D12QueryHeap)) return E_NOINTERFACE;
    ID3D12Device* pc = device(self).pc.Get();
    ID3D12QueryHeap* heap = nullptr;
    const HRESULT hr = pc->CreateQueryHeap(desc, IID_PPV_ARGS(&heap));
    check_health(pc, "create_query_heap");
    if (SUCCEEDED(hr)) *out = heap;
    return hr;
}

// Slot 41, CreateCommandSignature(desc, root signature, REFIID, void**) (site
// 0x14247954e, IID c36a797c-ec80-4f0a-8985-a7b2475082d1).
HRESULT __stdcall create_command_signature(void* self, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                           ID3D12RootSignature* root, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !iid) return E_POINTER;
    if (*iid != __uuidof(ID3D12CommandSignature)) return E_NOINTERFACE;
    D3D12_COMMAND_SIGNATURE_DESC value = *desc;
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> normalized;
    if (value.pArgumentDescs && value.NumArgumentDescs > 0) {
        normalized.assign(value.pArgumentDescs, value.pArgumentDescs + value.NumArgumentDescs);
        // Xbox-specific 12-byte indirect dispatch type 0x69 (site 0x1424795c6).
        for (auto& arg : normalized)
            if (static_cast<int>(arg.Type) == 105 && value.ByteStride == 12) arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        value.pArgumentDescs = normalized.data();
    }
    // Signatures that change no root arguments do not need the title's root
    // signature, and must not carry it: translated dispatches bind their own.
    const bool root_free = std::all_of(normalized.begin(), normalized.end(), [](const D3D12_INDIRECT_ARGUMENT_DESC& arg) {
        return arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW || arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ||
               arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH || arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    });
    if (root_free) root = nullptr;
    ID3D12CommandSignature* signature = nullptr;
    const HRESULT hr = device(self).pc->CreateCommandSignature(&value, root, IID_PPV_ARGS(&signature));
    if (FAILED(hr)) {
        std::string types;
        for (const auto& arg : normalized) types += std::format("{}{}", types.empty() ? "" : ", ", static_cast<int>(arg.Type));
        eprintln("D3D12: CreateCommandSignature failed (stride {}, count {}, types [{}], root_sig {}): 0x{:08x}",
                 value.ByteStride, value.NumArgumentDescs, types, root != nullptr, static_cast<std::uint32_t>(hr));
        return hr;
    }
    *out = signature;
    return S_OK;
}

}  // namespace

std::optional<TargetFormat> target_format(std::size_t handle) {
    std::lock_guard guard(g_target_lock);
    const auto found = g_targets.find(handle);
    if (found == g_targets.end()) return std::nullopt;
    return found->second;
}

ID3D12DescriptorHeap* native_heap(void* wrapped) { return com::Object<DescriptorHeap>::get(wrapped).value.pc.Get(); }
DescriptorHeap::~DescriptorHeap() { heap_destroyed(pc.Get()); }

std::optional<std::vector<D3D12_ROOT_PARAMETER_TYPE>> root_parameter_types(ID3D12RootSignature* root) {
    std::lock_guard guard(g_root_lock);
    const auto found = g_root_types.find(reinterpret_cast<std::uintptr_t>(root));
    if (found == g_root_types.end()) return std::nullopt;
    return found->second;
}

std::pair<std::uint32_t, std::uint32_t> dxgi_format_block(std::uint32_t format) {
    if (format >= 1 && format <= 4) return {1, 16};                                    // R32G32B32A32
    if (format >= 5 && format <= 8) return {1, 12};                                    // R32G32B32
    if (format >= 9 && format <= 22) return {1, 8};                                    // R16G16B16A16 / R32G32
    if ((format >= 23 && format <= 45) || (format >= 87 && format <= 93)) return {1, 4};  // 32-bit formats
    if (format >= 48 && format <= 59) return {1, 2};                                   // R8G8 / R16 / D16
    if (format >= 60 && format <= 66) return {1, 1};                                   // R8 / A8
    if ((format >= 70 && format <= 72) || (format >= 79 && format <= 81)) return {4, 8};   // BC1 / BC4
    if ((format >= 73 && format <= 78) || (format >= 82 && format <= 84) || (format >= 94 && format <= 99))
        return {4, 16};  // BC2 / BC3 / BC5 / BC6H / BC7
    return {1, 4};
}

std::optional<std::uint64_t> view_first_element(std::uint64_t offset, std::uint64_t width, std::uint64_t first,
                                                std::uint32_t count, std::uint32_t stride, std::int32_t format) {
    std::uint64_t bytes;
    if (stride != 0 && format == 0) bytes = stride;
    else if (stride == 0 && ((format >= 1 && format <= 45) || (format >= 48 && format <= 65)))
        bytes = dxgi_format_block(static_cast<std::uint32_t>(format)).second;
    else return std::nullopt;
    if (first > UINT64_MAX - count) return std::nullopt;
    const std::uint64_t elements = first + count;
    if (elements > UINT64_MAX / bytes || elements * bytes > width || offset % bytes != 0) return std::nullopt;
    if (first > UINT64_MAX - offset / bytes) return std::nullopt;
    return first + offset / bytes;
}

Slots view_slots() {
    return {
        {14, com::fn(&create_descriptor_heap)},
        {16, com::fn(&create_root_signature)},
        {17, com::fn(&create_constant_buffer_view)},
        {18, com::fn(&create_shader_resource_view)},
        {19, com::fn(&create_unordered_access_view)},
        {20, com::fn(&create_render_target_view)},
        {21, com::fn(&create_depth_stencil_view)},
        {24, com::fn(&copy_descriptors_simple)},
        {39, com::fn(&create_query_heap)},
        {41, com::fn(&create_command_signature)},
        {61, com::fn(&create_sampler_x)},
        {70, com::fn(&create_shader_resource_view_x)},
    };
}

}  // namespace xc::d3d12x
