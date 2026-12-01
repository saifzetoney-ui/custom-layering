// Runtime side of translated console shaders (contract in shader/hlsl.h):
// translated compute pipelines, descriptor shadowing for bindless access,
// and binding a translated dispatch's root constants.
//
// Descriptor shadowing. Each shader-visible CBV/SRV/UAV heap the title
// creates gets a translation heap and descriptor memory:
//   translation heap  slot 2i     a raw view of descriptor i (buffers), or its view (images)
//                     slot 2i+1   descriptor i's own view (typed buffer access)
//                     slot 2N     a raw SRV of descriptor memory
//                     2N+1 ...    a ring of raw SRVs for root buffers
//   descriptor memory 32 bytes per descriptor, read by translated shaders:
//                     {2i, stride << 16, size, slack, 0...}
// Descriptors written to non-visible heaps are remembered, so copies into a
// visible heap can be published there too.
#pragma once

#include "core/d3d12_device.h"
#include "core/shader.h"
#include "shader/hlsl.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <filesystem>
#include <span>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace xc::d3d12x {

// 32-bit addresses translated shaders see for descriptor tables.
inline constexpr std::uint32_t kResourceWindow = 0x10000000;  // + 32 bytes per resource descriptor
inline constexpr std::uint32_t kSamplerWindow = 0x60000000;   // + 16 bytes per sampler

// Resolves a table in one bound heap, including both full and truncated Xbox
// aliases and wraparound when adding the heap's byte offset.
std::optional<UINT> descriptor_table_index(std::uint64_t gpu_base, UINT count, UINT increment,
                                           std::optional<std::uint64_t> xbox_base, std::uint64_t handle);

struct Translation {
    ComPtr<ID3D12RootSignature> root;
    shader::hlsl::Interface contract;
    std::vector<shader::RootParam> layout;
    std::vector<std::uint8_t> sampler_tables;  // root slots whose tables hold samplers
    std::uint64_t key = 0;                     // hash of the console shader part
};

// Translates the console compute shader in `desc`. On success returns S_OK
// with the PC pipeline and its translation; otherwise E_NOTIMPL and `why`.
HRESULT translate_compute(Device& dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ComPtr<ID3D12PipelineState>& pso,
                          std::shared_ptr<const Translation>& translation, std::string& why);

// Fills the translation cache for one console shader part offline (the
// `shader-cache` command): same key and file format the layer reads. True
// when the part's compute program is cached (already, or now).
bool prewarm_compute(std::span<const std::uint8_t> dxil_part, const std::filesystem::path& cache_folder, std::string& why);

struct RootArguments {
    std::map<UINT, std::uint64_t> tables;               // root slot -> GPU descriptor handle
    std::map<UINT, std::map<UINT, UINT>> constants;     // root slot -> dword offset -> value
    struct View {
        std::uint64_t xbox = 0;
        std::optional<std::uint64_t> native;
    };
    std::map<UINT, View> views;                         // root slot -> address
};

// A console graphics pipeline (DeserializeGraphicsPipelineStateX), compiled
// on a worker pool. Draws skip it until `state` is 1. PC pipelines are made
// per draw from the bound targets and topology (`variants`).
struct GraphicsTranslation {
    std::uint64_t key = 0;
    std::atomic<int> state{0};  // 0 compiling, 1 ready, -1 failed
    std::string why;
    ComPtr<ID3D12RootSignature> root;
    std::vector<std::uint8_t> vs, ps;
    shader::hlsl::Interface vs_contract, ps_contract;
    std::vector<shader::RootParam> vs_layout, ps_layout;
    std::vector<std::uint8_t> vs_samplers, ps_samplers;  // root slots of sampler tables
    std::vector<shader::UsedResource> vs_resources, ps_resources;
    D3D12_BLEND_DESC blend{};
    D3D12_DEPTH_STENCIL_DESC depth{};
    D3D12_RASTERIZER_DESC raster{};
    std::mutex lock;
    std::map<std::string, ComPtr<ID3D12PipelineState>> variants;
};

// Copies a description's parts and starts translating them. Null with `why`
// when the description cannot be read.
std::shared_ptr<GraphicsTranslation> translate_graphics(Device& dev, const std::uint64_t* desc, std::string& why);

struct DrawTargets {
    DXGI_FORMAT colors[8] = {};
    UINT count = 0;
    DXGI_FORMAT depth = DXGI_FORMAT_UNKNOWN;
    UINT samples = 1;
};
struct DrawArguments {
    bool indexed = false;
    INT base_vertex = 0;
    UINT start_instance = 0;
    bool rectangle_list = false;
};

// Binds a translated draw: its PC pipeline for these targets and topology,
// the root signature, translation heap and both stages' root constants with
// the vertex-buffer and root-view tables. False with `why`.
bool bind_graphics(ID3D12GraphicsCommandList* list, GraphicsTranslation& t, const RootArguments& args,
                   const std::vector<D3D12_VERTEX_BUFFER_VIEW>& vertex_buffers, ID3D12DescriptorHeap* resources,
                   ID3D12DescriptorHeap* samplers, const DrawTargets& targets, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology,
                   const DrawArguments& draw, std::string& why);

// ---- descriptor shadowing (called by the view and heap slots) -------------
std::size_t heap_created(Device& dev, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC& desc,
                        std::uint64_t xbox_cpu_base = 0);
void heap_destroyed(ID3D12DescriptorHeap* heap);
std::size_t native_cpu_descriptor(std::size_t handle);
void shadow_srv(Device& dev, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::size_t dest);
void shadow_uav(Device& dev, ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, std::size_t dest);
void shadow_cbv(Device& dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC* native, std::size_t dest);
void shadow_copy(Device& dev, UINT count, std::size_t dest, std::size_t source, D3D12_DESCRIPTOR_HEAP_TYPE type);

// ---- dispatch -----------------------------------------------------------

// Binds the translated root signature, the translation heap and the root
// constants for one dispatch. `resources` and `samplers` are the title's
// bound shader-visible heaps (either may be null). False with `why` when the
// arguments cannot be expressed.
bool bind_translated(ID3D12GraphicsCommandList* list, const Translation& translation, const RootArguments& arguments,
                     ID3D12DescriptorHeap* resources, ID3D12DescriptorHeap* samplers, std::string& why);

}  // namespace xc::d3d12x
