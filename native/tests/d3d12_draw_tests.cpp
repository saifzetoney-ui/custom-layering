// GPU tests for round 2, driven through the device, list and queue vtables
// the way the title calls them. Ports of the Rust GPU tests in src/d3d12x.rs.
#include "core/com.h"
#include "core/d3d12x.h"
#include "core/d3d12_translate.h"
#include "core/shader.h"
#include "core/xmem.h"
#include "test.h"

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

using Release = std::uint32_t(__stdcall*)(void*);

template <class F, class... Args>
auto call(void* object, std::size_t slot, Args... args) {
    return xc::com::method<F>(object, slot)(object, args...);
}

void release(void* object) { xc::com::method<Release>(object, 2)(object); }

void* make_device() {
    for (const auto& host : xc::d3d12x::imports()) {
        if (std::string(host.name) != "D3D12XboxCreateDevice") continue;
        std::uint8_t params[0x50] = {};
        void* device = nullptr;
        using Create = HRESULT(__stdcall*)(void*, const std::uint8_t*, const void*, void**);
        if (FAILED(reinterpret_cast<Create>(host.address)(nullptr, params, nullptr, &device))) return nullptr;
        return device;
    }
    return nullptr;
}

// v0 = 1.0, v1 = 0.25, v2 = 0.5, v3 = v0 exported to MRT0 (as in the shader tests).
std::vector<std::uint8_t> constant_pixel_fixture() {
    const std::uint32_t code[] = {0xd5800000, 0x02010080, 0x7e0002f2, 0x7e0202ff, 0x3e800000,
                                  0x7e0402f0, 0x7e060300, 0xf800080f, 0x03020100, 0xbf810000};
    const std::size_t code_offset = 0x90, payload = code_offset + sizeof code, at = 48;
    std::vector<std::uint8_t> dxil(at + 16 + payload);
    const auto put32 = [&](std::size_t o, std::uint32_t v) { std::memcpy(&dxil[o], &v, 4); };
    const auto put64 = [&](std::size_t o, std::uint64_t v) { std::memcpy(&dxil[o], &v, 8); };
    std::memcpy(&dxil[24], "XDAT", 4);
    put32(28, 1);
    put32(36, 12);
    put32(40, static_cast<std::uint32_t>(at));
    put32(44, static_cast<std::uint32_t>(16 + payload));
    std::memcpy(&dxil[at], "FSSM", 4);
    put32(at + 4, 0x101);
    put64(at + 8, payload);
    put64(at + 16, 6);
    for (std::size_t field : {8, 16, 24, 32, 40, 48, 72, 96}) put64(at + 16 + field, 0xdeadbeefdeadbeefull);
    put64(at + 16 + 0x30, 0x78);
    put64(at + 16 + 0x78, code_offset);
    put64(at + 16 + 0x80, sizeof code);
    put32(at + 16 + 0x8c, 32);
    for (std::size_t i = 0; i < std::size(code); ++i) put32(at + 16 + code_offset + i * 4, code[i]);
    return dxil;
}

ComPtr<ID3DBlob> compile(const std::string& source, const char* entry, const char* target) {
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, entry, target, 0, 0, &blob, &errors)))
        throw std::runtime_error(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "D3DCompile failed");
    return blob;
}

template <class T>
struct alignas(void*) Subobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE kind;
    T data;
};

struct Stream {
    Subobject<ID3D12RootSignature*> root;
    Subobject<D3D12_SHADER_BYTECODE> vertex, pixel;
    Subobject<D3D12_RASTERIZER_DESC> rasterizer;
    Subobject<D3D12_DEPTH_STENCIL_DESC> depth;
    Subobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
    Subobject<D3D12_RT_FORMAT_ARRAY> targets;
};

constexpr std::uint32_t kAllocatorDirect = D3D12_COMMAND_LIST_TYPE_DIRECT;

}  // namespace

TEST(resolves_xbox_descriptor_tables_in_the_bound_heap) {
    using xc::d3d12x::descriptor_table_index;
    constexpr auto gpu = 0x100060000ull;
    CHECK_EQ(descriptor_table_index(gpu, 0x130000, 32, 0xe9960000u, 0xea4bef00).value_or(UINT_MAX), 0x5af78u);
    CHECK_EQ(descriptor_table_index(gpu, 0x130000, 32, 0xee7170fa0ull, 0xee7ccfea0ull).value_or(UINT_MAX), 0x5af78u);
    CHECK_EQ(descriptor_table_index(gpu, 0x130000, 32, 0xee7170fa0ull, 0xe7ccfea0ull).value_or(UINT_MAX), 0x5af78u);
    CHECK(!descriptor_table_index(gpu, 0x130000, 32, 0xee7170fa0ull, 0xfe7ccfea0ull));
    CHECK_EQ(descriptor_table_index(gpu, 8, 32, 0xffffffe0u, 0x20).value_or(UINT_MAX), 2u);
    CHECK_EQ(descriptor_table_index(gpu, 8, 32, 0xffffffe0u, gpu + 32).value_or(UINT_MAX), 1u);
    CHECK(!descriptor_table_index(gpu, 8, 32, 0xffffffe0u, 0x21));
    CHECK(!descriptor_table_index(gpu, 8, 32, 0xffffffe0u, 0xe0));
    CHECK_EQ(descriptor_table_index(gpu, 8, 32, std::nullopt, 0x60040).value_or(UINT_MAX), 2u);
}

// A translated Xbox pixel program drawn through the layer: PSO via slot 86,
// guest rasterizer state, an index buffer living in xmem memory (slot 133),
// a memory-wait split (slot 74) with depth bounds (slot 70), both draw forms,
// and a CPU marker (slot 71) published after the GPU completes.
TEST(draws_a_translated_pixel_shader_across_a_split_with_xmem_indices) {
    constexpr int kSize = 8;
    void* device = make_device();
    CHECK(device != nullptr);

    // Pipeline: PC vertex shader plus the HLSL lowered from the Xbox program.
    std::vector<xc::shader::Program> programs;
    CHECK(xc::shader::native_programs(constant_pixel_fixture(), programs) == nullptr);
    std::string pixel_source;
    CHECK(programs[0].constant_pixel_hlsl(pixel_source));
    const auto vs = compile(R"(float4 vs(uint id : SV_VertexID) : SV_Position {
        float2 v[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
        return float4(v[id], 0, 1); })", "vs", "vs_5_1");
    const auto ps = compile(pixel_source, "ps", "ps_5_1");
    ComPtr<ID3DBlob> root_blob;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{};
    CHECK(SUCCEEDED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, nullptr)));
    ID3D12RootSignature* root = nullptr;  // device slot 16
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, UINT, const void*, std::size_t, const GUID*, void**)>(
                 device, 16, 0u, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                 &__uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&root)),
             S_OK);
    D3D12_RT_FORMAT_ARRAY formats{};
    formats.NumRenderTargets = 1;
    formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_RASTERIZER_DESC rasterizer{};
    rasterizer.FillMode = D3D12_FILL_MODE_SOLID;
    rasterizer.CullMode = D3D12_CULL_MODE_NONE;
    rasterizer.DepthClipEnable = TRUE;
    D3D12_DEPTH_STENCIL_DESC depth{};
    depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    Stream stream{{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root},
                  {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, {vs->GetBufferPointer(), vs->GetBufferSize()}},
                  {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {ps->GetBufferPointer(), ps->GetBufferSize()}},
                  {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, rasterizer},
                  {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, depth},
                  {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE},
                  {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats}};
    const D3D12_PIPELINE_STATE_STREAM_DESC stream_desc{sizeof stream, &stream};
    void* pipeline = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, const GUID*, void**)>(
                 device, 86, &stream_desc, &__uuidof(ID3D12PipelineState), &pipeline),
             S_OK);

    // Render target through device slots 27/14/20 (committed resource, RTV heap, view).
    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, kSize, kSize, 1, 1,
                                    DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource* target = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, const D3D12_HEAP_PROPERTIES*, std::int32_t, const D3D12_RESOURCE_DESC*,
                                      std::uint32_t, const D3D12_CLEAR_VALUE*, const GUID*, void**)>(
                 device, 27, &default_heap, 0, &target_desc, std::uint32_t{D3D12_RESOURCE_STATE_RENDER_TARGET}, nullptr,
                 &__uuidof(ID3D12Resource), reinterpret_cast<void**>(&target)),
             S_OK);
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    void* rtv_heap = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, const void*, void**)>(
                 device, 14, &rtv_heap_desc, nullptr, &rtv_heap),
             S_OK);
    const std::size_t rtv = call<std::size_t(__stdcall*)(void*)>(rtv_heap, 9);
    call<void(__stdcall*)(void*, ID3D12Resource*, const void*, std::size_t)>(device, 20, target, nullptr, rtv);

    // Index buffer in the xmem GPU pool, registered by slot 133.
    auto* pool = static_cast<std::uint8_t*>(xc::xmem::virtual_alloc(nullptr, xc::xmem::kPage, 0x20003000, 0, 0x2404));
    CHECK(pool != nullptr);
    const std::uint16_t indices[] = {0, 1, 2};
    std::memcpy(pool, indices, sizeof indices);
    const D3D12_RESOURCE_DESC pool_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, xc::xmem::kPage, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                        {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    void* pool_buffer = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC*, std::uint32_t,
                                      const D3D12_CLEAR_VALUE*, const GUID*, void**)>(
                 device, 133, reinterpret_cast<std::uint64_t>(pool), &pool_desc, 0u, nullptr,
                 &__uuidof(ID3D12Resource), &pool_buffer),
             S_OK);

    // Queue, allocator, list.
    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    void* queue = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, const D3D12_COMMAND_QUEUE_DESC*, const void*, void**)>(
                 device, 8, &queue_desc, nullptr, &queue),
             S_OK);
    void* allocator = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, std::int32_t, const void*, void**)>(device, 9, std::int32_t{kAllocatorDirect},
                                                                                nullptr, &allocator),
             S_OK);
    using CreateList = HRESULT(__stdcall*)(void*, UINT, std::int32_t, void*, void*, const void*, void**);
    void *list = nullptr, *empty = nullptr;
    CHECK_EQ(call<CreateList>(device, 12, 0u, std::int32_t{kAllocatorDirect}, allocator, nullptr, nullptr, &list), S_OK);
    // An empty list closes, resets and closes without native backing.
    CHECK_EQ(call<CreateList>(device, 12, 0u, std::int32_t{kAllocatorDirect}, allocator, nullptr, nullptr, &empty), S_OK);
    CHECK_EQ(call<HRESULT(__stdcall*)(void*)>(empty, 9), S_OK);
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, void*, void*)>(empty, 10, allocator, nullptr), S_OK);
    CHECK_EQ(call<HRESULT(__stdcall*)(void*)>(empty, 9), S_OK);
    // The Xbox-facing prefix stays zero so the title's inline paths defer to the vtable.
    const auto* fields = static_cast<const std::uint64_t*>(list);
    CHECK(fields[3] == 0 && fields[6] == 0);

    call<void(__stdcall*)(void*, void*)>(list, 25, pipeline);
    release(pipeline);  // the list retains the native pipeline through submission
    call<void(__stdcall*)(void*, ID3D12RootSignature*)>(list, 34, root);
    call<void(__stdcall*)(void*, std::int32_t)>(list, 20, std::int32_t{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST});
    const D3D12_VIEWPORT viewport{0, 0, kSize, kSize, 0, 1};
    const RECT scissor{0, 0, kSize, kSize};
    call<void(__stdcall*)(void*, UINT, const D3D12_VIEWPORT*)>(list, 21, 1u, &viewport);
    call<void(__stdcall*)(void*, UINT, const RECT*)>(list, 22, 1u, &scissor);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle{rtv};
    call<void(__stdcall*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(
        list, 50, 1u, &rtv_handle, TRUE, nullptr);
    // Replace the source descriptor with a null view: the list owns its snapshot.
    D3D12_RENDER_TARGET_VIEW_DESC null_view{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
    call<void(__stdcall*)(void*, ID3D12Resource*, const void*, std::size_t)>(device, 20, nullptr, &null_view, rtv);
    const D3D12_INDEX_BUFFER_VIEW ib{reinterpret_cast<std::uint64_t>(pool), sizeof indices, DXGI_FORMAT_R16_UINT};
    call<void(__stdcall*)(void*, const D3D12_INDEX_BUFFER_VIEW*)>(list, 47, &ib);
    call<void(__stdcall*)(void*, float, float)>(list, 70, 0.25f, 0.75f);
    call<void(__stdcall*)(void*, UINT, UINT, UINT, UINT)>(list, 12, 3u, 1u, 0u, 0u);

    // Split at a memory wait that is already satisfied, then draw indexed.
    auto* wait_value = static_cast<std::uint64_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    *wait_value = 1;
    call<void(__stdcall*)(void*, std::uintptr_t, std::uint32_t, std::uint64_t, std::uint32_t)>(
        list, 74, reinterpret_cast<std::uintptr_t>(wait_value), 7u, std::uint64_t{1}, 1u);
    call<void(__stdcall*)(void*, UINT, UINT, UINT, INT, UINT)>(list, 13, 3u, 1u, 0u, 0, 0u);
    auto* marker = reinterpret_cast<std::uint32_t*>(wait_value + 1);
    call<void(__stdcall*)(void*, std::uintptr_t, std::uint32_t, std::uint32_t, std::uint32_t)>(
        list, 71, reinterpret_cast<std::uintptr_t>(marker), 0xc0ffeeu, 0u, 0u);
    CHECK_EQ(call<HRESULT(__stdcall*)(void*)>(list, 9), S_OK);
    CHECK(*marker == 0);  // published only after the GPU completes the segment
    void* lists[] = {empty, list};
    call<void(__stdcall*)(void*, UINT, void* const*)>(queue, 10, 2u, lists);
    CHECK_EQ(*marker, 0xc0ffeeu);

    // Read back the render target on a native list.
    ComPtr<ID3D12CommandQueue> copy_queue;
    const D3D12_COMMAND_QUEUE_DESC copy_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12Device> target_device;
    target->GetDevice(IID_PPV_ARGS(&target_device));
    CHECK(SUCCEEDED(target_device->CreateCommandQueue(&copy_desc, IID_PPV_ARGS(&copy_queue))));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 total = 0;
    target_device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    const D3D12_HEAP_PROPERTIES readback_heap{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC readback_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                            {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> readback;
    CHECK(SUCCEEDED(target_device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &readback_desc,
                                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));
    ComPtr<ID3D12CommandAllocator> copy_allocator;
    ComPtr<ID3D12GraphicsCommandList> copy_list;
    target_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&copy_allocator));
    target_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, copy_allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&copy_list));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {target, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    copy_list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    copy_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    copy_list->Close();
    ID3D12CommandList* native_lists[] = {copy_list.Get()};
    copy_queue->ExecuteCommandLists(1, native_lists);
    ComPtr<ID3D12Fence> fence;
    target_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    copy_queue->Signal(fence.Get(), 1);
    for (int i = 0; i < 5000 && fence->GetCompletedValue() != 1; ++i) Sleep(1);
    CHECK_EQ(fence->GetCompletedValue(), UINT64{1});
    std::uint8_t* pixels = nullptr;
    CHECK(SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(&pixels))));
    int matching = 0;
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            const std::uint8_t* p = pixels + footprint.Footprint.RowPitch * y + 4 * x;
            matching += p[0] == 255 && p[1] == 64 && p[2] == 128 && p[3] == 255;
        }
    readback->Unmap(0, nullptr);
    CHECK_EQ(matching, kSize * kSize);
    CHECK_EQ(call<HRESULT(__stdcall*)(void*)>(device, 37), S_OK);

    VirtualFree(wait_value, 0, MEM_RELEASE);
    release(list);
    release(empty);
    release(allocator);
    release(queue);
    release(rtv_heap);
    target->Release();
    root->Release();
    static_cast<ID3D12Resource*>(pool_buffer)->Release();
    release(device);
}

// CBVs at 16-byte offsets inside shared memory are refused, not passed to the
// driver (which removes the device on an unaligned CBV).
TEST(refuses_cbvs_at_unaligned_shared_offsets_and_keeps_the_device) {
    void* device = make_device();
    CHECK(device != nullptr);
    auto* pool = static_cast<std::uint8_t*>(xc::xmem::virtual_alloc(nullptr, xc::xmem::kPage, 0x20003000, 0, 0x2404));
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, xc::xmem::kPage, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                   {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    void* buffer = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC*, std::uint32_t,
                                      const D3D12_CLEAR_VALUE*, const GUID*, void**)>(
                 device, 133, reinterpret_cast<std::uint64_t>(pool), &desc, 0u, nullptr, &__uuidof(ID3D12Resource),
                 &buffer),
             S_OK);
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
    void* heap = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, const void*, void**)>(device, 14, &heap_desc,
                                                                                                    nullptr, &heap),
             S_OK);
    const std::size_t handle = call<std::size_t(__stdcall*)(void*)>(heap, 9);
    using CreateCbv = void(__stdcall*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, std::size_t);
    const D3D12_CONSTANT_BUFFER_VIEW_DESC aligned{reinterpret_cast<std::uint64_t>(pool) + 0x100, 0x60};
    const D3D12_CONSTANT_BUFFER_VIEW_DESC unaligned{reinterpret_cast<std::uint64_t>(pool) + 0x120, 0x60};
    call<CreateCbv>(device, 17, &aligned, handle);
    call<CreateCbv>(device, 17, &unaligned, handle);
    CHECK_EQ(call<HRESULT(__stdcall*)(void*)>(device, 37), S_OK);  // still healthy
    release(heap);
    static_cast<ID3D12Resource*>(buffer)->Release();
    release(device);
}

// A 48-byte structured SRV on a slice whose page offset (0xb950) is not a
// multiple of 48 is placed on a parent starting two pages earlier.
TEST(structured_views_of_slices_use_an_earlier_parent_when_needed) {
    void* device = make_device();
    CHECK(device != nullptr);
    auto* pool = static_cast<std::uint8_t*>(xc::xmem::virtual_alloc(nullptr, 4 * xc::xmem::kPage, 0x20003000, 0, 0x2404));
    CHECK(pool != nullptr);
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 48, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    void* slice = nullptr;
    const std::uint64_t address = reinterpret_cast<std::uint64_t>(pool) + 2 * xc::xmem::kPage + 0xb950;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC*, std::uint32_t,
                                      const D3D12_CLEAR_VALUE*, const GUID*, void**)>(
                 device, 133, address, &desc, 0u, nullptr, &__uuidof(ID3D12Resource), &slice),
             S_OK);
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
    void* heap = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, const void*, void**)>(device, 14, &heap_desc,
                                                                                                    nullptr, &heap),
             S_OK);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_UNKNOWN, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    srv.Buffer = {0, 1, 48, D3D12_BUFFER_SRV_FLAG_NONE};
    call<void(__stdcall*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::size_t)>(
        device, 18, slice, &srv, call<std::size_t(__stdcall*)(void*)>(heap, 9));
    CHECK_EQ(call<HRESULT(__stdcall*)(void*)>(device, 37), S_OK);  // the view was valid
    release(heap);
    release(slice);
    release(device);
}
