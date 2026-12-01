// Internal types shared by the d3d12_xs.dll port (d3d12x.cpp and its
// d3d12_*.cpp neighbours). Port of the device half of src/d3d12x.rs.
#pragma once

#include "core/com.h"
#include "core/process.h"

#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace xc::d3d12x {

using Microsoft::WRL::ComPtr;

// Bytes of the creation parameters GTA VI zeroes and fills (site 0x14247857e):
// +0x00 0x20004, +0x08 0x100000, +0x20/+0x24 option bytes, +0x28 1, +0x3c 0x20.
inline constexpr std::size_t kDeviceParamsSize = 0x50;
// GTA VI calls through offsets up to +0x428 (slot 133) on the device (site
// 0x1424745e4), so this is generous.
inline constexpr std::size_t kDeviceSlots = 192;

// A GPU-visible window over Xbox memory: title address -> native GPU VA.
struct GpuVaMapping {
    std::uint64_t xbox_va;
    std::uint64_t size;
    std::uint64_t gpu_va;
    ComPtr<ID3D12Resource> resource;

    std::optional<std::uint64_t> translate(std::uint64_t address, std::uint64_t bytes) const {
        if (address < xbox_va || address - xbox_va > size || bytes > size - (address - xbox_va)) return std::nullopt;
        return gpu_va + (address - xbox_va);
    }
    bool contains_native(std::uint64_t address, std::uint64_t bytes) const {
        return address >= gpu_va && address - gpu_va <= size && bytes <= size - (address - gpu_va);
    }
};

struct VaMappings {
    std::mutex lock;
    std::vector<GpuVaMapping> entries;
};

// The Xbox device the game holds: a PC Direct3D 12 device underneath.
struct Device {
    ComPtr<ID3D12Device> pc;
    std::array<std::uint8_t, kDeviceParamsSize> params;  // read when the creation options are decoded
    std::shared_ptr<VaMappings> va_mappings;
};

inline Device& device(void* self) { return com::Object<Device>::get(self).value; }

// Logs the first device removal with the site that noticed it.
void check_health(ID3D12Device* pc, const char* site);

// True if [address, address+len) is committed, readable CPU memory.
bool is_readable_cpu_range(std::uint64_t address, std::size_t len);

// Signals a fresh fence on `queue` and waits up to 5 s for it.
bool wait_for_queue(ID3D12CommandQueue* queue, std::string& error);

// Xbox tiling layouts (>= 4) and high Xbox flags normalized to PC defaults.
void sanitize_resource_desc(D3D12_RESOURCE_DESC& desc);
D3D12_RESOURCE_STATES barrier_layout_to_state(std::uint32_t layout);
std::int32_t committed_resource(void* self, const D3D12_HEAP_PROPERTIES* heap, std::int32_t heap_flags,
                                const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                const D3D12_CLEAR_VALUE* clear, const GUID* iid, void** out);

// Device slot tables contributed by each file: {slot, function}.
using Slots = std::vector<std::pair<std::size_t, std::uintptr_t>>;
Slots device_slots();    // d3d12x.cpp
Slots resource_slots();  // d3d12_resource.cpp
Slots queue_slots();     // d3d12_queue.cpp (device-side: queues, fences, pacing)
Slots list_slots();      // d3d12_list.cpp (allocators, command lists)
Slots view_slots();      // d3d12_views.cpp (heaps, root signatures, views, samplers)
Slots pipeline_slots();  // d3d12_pipeline.cpp

// A sub-range of a shared parent buffer at a title address that is not
// 64 KiB aligned (d3d12_resource.cpp).
struct BufferSlice {
    ComPtr<ID3D12Resource> parent;
    D3D12_RESOURCE_DESC desc;
    std::uint64_t xbox_va, offset, gpu_va;
};
// The slice behind a resource pointer, if it is one of the layer's slices.
const BufferSlice* buffer_slice(void* resource);
// A placed parent buffer covering [base, base+desc.Width), reused when one exists.
HRESULT shared_buffer_parent(Device& dev, std::uint64_t base, const D3D12_RESOURCE_DESC& desc,
                             ComPtr<ID3D12Resource>& parent, std::uint64_t& gpu_base, std::string& error);

// The game's descriptor heap: a PC heap underneath (d3d12_views.cpp).
struct DescriptorHeap {
    ComPtr<ID3D12DescriptorHeap> pc;
    std::size_t cpu;
    ~DescriptorHeap();
};
ID3D12DescriptorHeap* native_heap(void* wrapped);

// Root parameter types of a root signature the device created, if known.
std::optional<std::vector<D3D12_ROOT_PARAMETER_TYPE>> root_parameter_types(ID3D12RootSignature* root);

struct Translation;          // d3d12_translate.h
struct GraphicsTranslation;  // d3d12_translate.h

// The game's pipeline state: a PC pipeline underneath (d3d12_pipeline.cpp),
// with the translation contract when it runs a translated console shader.
struct PipelineState {
    ComPtr<ID3D12PipelineState> pc;
    std::shared_ptr<const Translation> translation;
    std::shared_ptr<GraphicsTranslation> graphics;  // a console graphics pipeline (no PC pipeline until a draw)
};
const std::uintptr_t* pipeline_state_vtable();
// The native pipeline behind a wrapped one, or null when it is not one.
ID3D12PipelineState* native_pipeline(void* wrapped);
// The translation of a wrapped pipeline, or null for a PC pipeline.
std::shared_ptr<const Translation> pipeline_translation(void* wrapped);
// The graphics translation of a wrapped pipeline, or null.
std::shared_ptr<GraphicsTranslation> pipeline_graphics(void* wrapped);
// True for a wrapped pipeline object of this layer.
bool is_wrapped_pipeline(void* wrapped);

// Format and sample count of a render target or depth-stencil view the
// title created (by CPU descriptor handle).
struct TargetFormat {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT samples = 1;
    std::uintptr_t resource_id = 0;
};
std::optional<TargetFormat> target_format(std::size_t handle);

// (block dimension, bytes per block) for common DXGI formats.
std::pair<std::uint32_t, std::uint32_t> dxgi_format_block(std::uint32_t format);

// First element of a buffer view moved by `offset` bytes into its parent, if
// the element size divides the offset and the view fits `width` bytes.
std::optional<std::uint64_t> view_first_element(std::uint64_t offset, std::uint64_t width, std::uint64_t first,
                                                std::uint32_t count, std::uint32_t stride, std::int32_t format);

// XboxBvhBuilder.dll and xg_xs.dll imports (d3d12_xbox_libs.cpp).
std::vector<HostImport> xbox_library_imports();

// Queue slots 10 and 35: submits the layer's wrapped command lists (d3d12_list.cpp).
void queue_execute(ID3D12CommandQueue* queue, UINT count, void* const* lists);

// Device slot 0 (DXGI bridge, d3d12_dxgi.cpp).
std::int32_t __stdcall device_query_interface(void* self, const void* iid, void** out);

const std::uintptr_t* device_vtable();

inline std::int32_t result(HRESULT hr) { return static_cast<std::int32_t>(hr); }

}  // namespace xc::d3d12x
