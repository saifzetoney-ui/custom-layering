// End to end: a hand-encoded console compute program is lifted, lowered to
// HLSL, compiled by DXC and dispatched on this machine's GPU under the
// runtime contract in shader/hlsl.h (root constants, descriptor memory,
// bindless heap). Returns early when the GPU, SM 6.7 or DXC is missing.
#include "core/shader.h"
#include "shader/dxc.h"
#include "shader/hlsl.h"
#include "shader/ir.h"
#include "test.h"

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
using namespace xc::shader;

namespace {

ComPtr<ID3D12Device> wave64_device() {
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) return nullptr;
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_7};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof model)) || model.HighestShaderModel < D3D_SHADER_MODEL_6_7)
        return nullptr;
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof waves)) || waves.WaveLaneCountMax < 64) return nullptr;
    return device;
}

ComPtr<ID3D12Resource> buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    const D3D12_HEAP_PROPERTIES properties{heap};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    ComPtr<ID3D12Resource> resource;
    device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource));
    return resource;
}

}  // namespace

TEST(runs_a_lowered_console_compute_program_on_the_gpu) {
    const auto device = wave64_device();
    if (!device || dxc::folder().empty()) {
        std::printf("    skipped: %s\n", device ? "DXC not found" : "no wave64 SM 6.7 GPU");
        return;
    }

    // out[tid] = tid * tid, through a buffer descriptor fetched from a root table.
    const std::uint32_t code[] = {
        0xbe820300,              // s_mov_b32 s2, s0                    table address (user data 0)
        0xbe830380,              // s_mov_b32 s3, 0
        0xf4080101, 0xfa000000,  // s_load_dwordx4 s[4:7], s[2:3], 0x0
        0xbf8cc07f,              // s_waitcnt lgkmcnt(0)
        0x34020082,              // v_lshlrev_b32 v1, 2, v0
        0x16040100,              // v_mul_u32_u24 v2, v0, v0
        0xe0701000, 0x80010201,  // buffer_store_dword v2, v1, s[4:7], 0 offen
        0xbf810000,              // s_endpgm
    };
    Program meta{"CS", 64, {}, 8};
    meta.code.resize(sizeof code);
    std::memcpy(meta.code.data(), code, sizeof code);
    meta.stage_data.resize(0x34);
    const std::uint32_t rsrc2 = 2 << 1, threads[3] = {64, 1, 1};
    std::memcpy(meta.stage_data.data() + 0x24, &rsrc2, 4);
    std::memcpy(meta.stage_data.data() + 0x28, threads, 12);
    meta.layout.push_back({3, 0, 1, 0, 0, 0});      // slot 0: a table at user data 0
    meta.used.push_back({3, 3, 0, 0, 8, 8, 0, 0});  // u0 at its start

    ir::Program lifted;
    ir::Error error;
    CHECK(ir::lift(code, {.wave64 = true, .vgprs = 8}, lifted, error));
    hlsl::Output lowered;
    if (!hlsl::lower_compute(lifted, meta, lowered)) ::xc::test::failed(__FILE__, __LINE__, lowered.error);
    CHECK_EQ(lowered.contract.root_constants, 8u);
    const auto compiled = dxc::compile(lowered.source, L"main", L"cs_6_7");
    if (!compiled.ok) ::xc::test::failed(__FILE__, __LINE__, compiled.messages);

    ComPtr<ID3D12RootSignature> root;
    CHECK(SUCCEEDED(device->CreateRootSignature(0, compiled.dxil.data(), compiled.dxil.size(), IID_PPV_ARGS(&root))));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root.Get();
    pso_desc.CS = {compiled.dxil.data(), compiled.dxil.size()};
    ComPtr<ID3D12PipelineState> pso;
    CHECK(SUCCEEDED(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso))));

    // Heap: 0 a raw UAV of the output, 1 a raw SRV of descriptor memory.
    const auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    const auto memory = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    const auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(out && memory && readback);
    std::uint32_t* descriptors = nullptr;
    CHECK(SUCCEEDED(memory->Map(0, nullptr, reinterpret_cast<void**>(&descriptors))));
    const std::uint32_t v_sharp[8] = {0 /* heap index */, 4u << 16 /* stride */, 64 /* records */, 0, 0, 0, 0, 0};
    std::memcpy(descriptors, v_sharp, sizeof v_sharp);
    memory->Unmap(0, nullptr);
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap))));
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
    uav.Buffer = {0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
    device->CreateUnorderedAccessView(out.Get(), nullptr, &uav, heap->GetCPUDescriptorHandleForHeapStart());
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    srv.Buffer = {0, 64, 0, D3D12_BUFFER_SRV_FLAG_RAW};
    device->CreateShaderResourceView(memory.Get(), &srv, {heap->GetCPUDescriptorHandleForHeapStart().ptr + step});

    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(SUCCEEDED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))));
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list));
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root.Get());
    // user data: s0 = the table's address (descriptor memory base + 0), s1 unused;
    // then descriptor memory's heap index and base address, the sampler base.
    const std::uint32_t constants[8] = {0x1000, 0, 1, 0x1000, 0x60000000, 0, 0, 0};
    list->SetComputeRoot32BitConstants(0, 8, constants, 0);
    list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    list->CopyResource(readback.Get(), out.Get());
    CHECK(SUCCEEDED(list->Close()));
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    queue->Signal(fence.Get(), 1);
    fence->SetEventOnCompletion(1, nullptr);
    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));

    const std::uint32_t* result = nullptr;
    CHECK(SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<std::uint32_t**>(&result)))));
    bool all = true;
    for (std::uint32_t i = 0; i < 64; ++i) all = all && result[i] == i * i;
    const std::uint32_t at5 = result[5], at63 = result[63];
    readback->Unmap(0, nullptr);
    CHECK_EQ(at5, 25u);
    CHECK_EQ(at63, 3969u);
    CHECK(all);
}
