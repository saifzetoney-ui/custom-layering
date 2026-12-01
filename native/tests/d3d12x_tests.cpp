// Ports of the src/d3d12x.rs tests for the ported entry points.
#include "core/d3d12x.h"
#include "test.h"

#include <windows.h>

TEST(records_the_virtual_memory_descriptor) {
    std::uint8_t desc[xc::d3d12x::kVirtualMemoryDescSize] = {};
    desc[4] = 4;
    CHECK_EQ(xc::d3d12x::configure_virtual_memory(nullptr), static_cast<std::int32_t>(E_INVALIDARG));
    CHECK_EQ(xc::d3d12x::configure_virtual_memory(desc), static_cast<std::int32_t>(S_OK));
    const auto recorded = xc::d3d12x::virtual_memory_desc();
    CHECK(recorded && std::equal(recorded->begin(), recorded->end(), desc));
}

// ---- Round 1: device, queues, fences, pacing, shared buffers (GPU) -------------

#include "core/com.h"
#include "core/d3d12_translate.h"
#include "core/xmem.h"

#include <d3d12.h>

#include <chrono>
#include <thread>

namespace {

using CreateDevice = HRESULT(__stdcall*)(void*, const std::uint8_t*, const void*, void**);

void* make_device() {
    for (const auto& host : xc::d3d12x::imports()) {
        if (std::string(host.name) != "D3D12XboxCreateDevice") continue;
        std::uint8_t params[0x50] = {};
        void* device = nullptr;
        if (FAILED(reinterpret_cast<CreateDevice>(host.address)(nullptr, params, nullptr, &device))) return nullptr;
        return device;
    }
    return nullptr;
}

template <class F, class... Args>
auto call(void* object, std::size_t slot, Args... args) {
    return xc::com::method<F>(object, slot)(object, args...);
}

using Release = std::uint32_t(__stdcall*)(void*);

}  // namespace

TEST(creates_a_device_queue_and_fence_and_signals_through_them) {
    void* device = make_device();
    CHECK(device != nullptr);
    CHECK(call<UINT(__stdcall*)(void*)>(device, 7) >= 1u);  // GetNodeCount

    D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    desc.Flags = static_cast<D3D12_COMMAND_QUEUE_FLAGS>(0x2);  // Xbox-only flag, dropped
    void* queue = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, const D3D12_COMMAND_QUEUE_DESC*, const void*, void**)>(device, 8, &desc,
                                                                                                   nullptr, &queue),
             S_OK);
    void* fence = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, UINT64, std::int32_t, const void*, void**)>(device, 36, UINT64{0},
                                                                                        std::int32_t{D3D12_FENCE_FLAG_SHARED},
                                                                                        nullptr, &fence),
             S_OK);
    const auto* mirror = call<const std::uint64_t*(__stdcall*)(void*)>(fence, 12);
    CHECK(mirror && *mirror == 0);
    // Queue slot 16 signals the native fence; the mirror follows it.
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, void*, UINT64)>(queue, 16, fence, UINT64{5}), S_OK);
    for (int i = 0; i < 1000 && call<UINT64(__stdcall*)(void*)>(fence, 8) != 5; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(call<UINT64(__stdcall*)(void*)>(fence, 8), UINT64{5});
    for (int i = 0; i < 100 && *mirror != 5; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK_EQ(*mirror, std::uint64_t{5});
    // CPU-side signal (fence slot 10).
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, UINT64)>(fence, 10, UINT64{9}), S_OK);
    CHECK_EQ(*mirror, std::uint64_t{9});
    UINT64 frequency = 0;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, UINT64*)>(queue, 18, &frequency), S_OK);
    CHECK(frequency > 0);

    xc::com::method<Release>(fence, 2)(fence);
    xc::com::method<Release>(queue, 2)(queue);
    CHECK_EQ(call<HRESULT(__stdcall*)(void*)>(device, 37), S_OK);
    xc::com::method<Release>(device, 2)(device);
}

TEST(paces_frame_events_at_the_requested_interval) {
    void* device = make_device();
    CHECK(device != nullptr);
    using SetInterval = HRESULT(__stdcall*)(void*, void*, std::uint32_t, std::uint32_t, std::uint32_t);
    using Schedule = HRESULT(__stdcall*)(void*, std::uint32_t, std::uint32_t, std::uint32_t);
    using Wait = HRESULT(__stdcall*)(void*, std::uint32_t, std::uint32_t, const void*, std::uint32_t, std::uint64_t*);
    CHECK_EQ(call<SetInterval>(device, 78, nullptr, 10000u, 1u, 0u), S_OK);  // 10 ms
    CHECK_EQ(call<Schedule>(device, 79, 0u, 0u, 0u), S_OK);
    std::uint64_t first = 0, second = 0;
    const auto start = std::chrono::steady_clock::now();
    CHECK_EQ(call<Wait>(device, 80, 0u, 1000u, nullptr, 0u, &first), S_OK);
    CHECK_EQ(call<Wait>(device, 80, 0u, 1000u, nullptr, 0u, &second), S_OK);
    const auto waited = std::chrono::steady_clock::now() - start;
    CHECK(second == first + 1);
    CHECK(waited >= std::chrono::milliseconds(8));
    // A zero timeout polls: not ready yet, but flag 2 still hands out a token.
    std::uint64_t polled = 0;
    CHECK_EQ(call<Wait>(device, 80, 0u, 0u, nullptr, 2u, &polled), S_FALSE);
    CHECK(polled == second + 1);
    xc::com::method<Release>(device, 2)(device);
}

TEST(places_buffers_and_slices_on_shared_xmem_memory) {
    void* device = make_device();
    CHECK(device != nullptr);
    // The startup GPU pool (protect 0x2404) is one shared section.
    auto* pool = static_cast<std::uint8_t*>(xc::xmem::virtual_alloc(nullptr, 4 * xc::xmem::kPage, 0x20003000, 0, 0x2404));
    CHECK(pool != nullptr);
    pool[0x10] = 0x5a;
    pool[xc::xmem::kPage + 0x6fc0] = 0xa5;
    using CreateAt = HRESULT(__stdcall*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC*, std::uint32_t,
                                         const D3D12_CLEAR_VALUE*, const GUID*, void**);
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, xc::xmem::kPage, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                             D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    void* buffer = nullptr;
    CHECK_EQ(call<CreateAt>(device, 133, reinterpret_cast<std::uint64_t>(pool), &desc, 0u, nullptr,
                            &__uuidof(ID3D12Resource), &buffer),
             S_OK);
    CHECK(static_cast<ID3D12Resource*>(buffer)->GetGPUVirtualAddress() != 0);

    // A 16-byte buffer at an unaligned address becomes a slice of a parent.
    D3D12_RESOURCE_DESC tiny = desc;
    tiny.Width = 16;
    void* slice = nullptr;
    const auto address = reinterpret_cast<std::uint64_t>(pool) + xc::xmem::kPage + 0x6fc0;
    CHECK_EQ(call<CreateAt>(device, 133, address, &tiny, 0u, nullptr, &__uuidof(ID3D12Resource), &slice), S_OK);
    void* mapped = nullptr;
    CHECK_EQ(call<HRESULT(__stdcall*)(void*, UINT, const D3D12_RANGE*, void**)>(slice, 8, 0u, nullptr, &mapped), S_OK);
    CHECK(mapped == reinterpret_cast<void*>(address) && *static_cast<std::uint8_t*>(mapped) == 0xa5);
    const auto slice_va = call<D3D12_GPU_VIRTUAL_ADDRESS(__stdcall*)(void*)>(slice, 11);
    CHECK(slice_va % 0x10000 == 0x6fc0);

    // Unbacked memory is refused rather than silently copied.
    D3D12_RESOURCE_DESC elsewhere = desc;
    void* refused = reinterpret_cast<void*>(1);
    std::vector<std::uint8_t> heap_memory(0x30000);
    const auto aligned = (reinterpret_cast<std::uint64_t>(heap_memory.data()) + 0xffff) & ~0xffffull;
    CHECK(FAILED(call<CreateAt>(device, 133, aligned, &elsewhere, 0u, nullptr, &__uuidof(ID3D12Resource), &refused)));
    CHECK(refused == nullptr);

    xc::com::method<Release>(slice, 2)(slice);
    static_cast<ID3D12Resource*>(buffer)->Release();
    xc::com::method<Release>(device, 2)(device);
}

TEST(copies_guest_staging_descriptors_without_losing_unaligned_cbv_ranges) {
    SetEnvironmentVariableW(L"XBOX_COMPAT_GUESTSTAGINGVIEWS", L"1");
    const auto reset_option = [](void*) { SetEnvironmentVariableW(L"XBOX_COMPAT_GUESTSTAGINGVIEWS", nullptr); };
    const std::unique_ptr<void, decltype(reset_option)> option_guard{reinterpret_cast<void*>(1), reset_option};
    void* device = make_device();
    CHECK(device != nullptr);
    auto* pool = static_cast<std::uint8_t*>(xc::xmem::virtual_alloc(nullptr, xc::xmem::kPage, 0x20003000, 0, 0x2404));
    CHECK(pool != nullptr);
    const D3D12_RESOURCE_DESC buffer_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, xc::xmem::kPage, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                        D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource* buffer = nullptr;
    using CreateBuffer = HRESULT(__stdcall*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC*, std::uint32_t,
                                             const D3D12_CLEAR_VALUE*, const GUID*, ID3D12Resource**);
    CHECK_EQ(call<CreateBuffer>(device, 133, reinterpret_cast<std::uint64_t>(pool), &buffer_desc, 0u, nullptr,
                                &__uuidof(ID3D12Resource), &buffer), S_OK);

    void* heap = nullptr;
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
    using CreateHeap = HRESULT(__stdcall*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, const void*, void**);
    CHECK_EQ(call<CreateHeap>(device, 14, &heap_desc, nullptr, &heap), S_OK);
    const auto start = call<std::size_t(__stdcall*)(void*)>(heap, 9);
    CHECK(xc::d3d12x::native_cpu_descriptor(start) != start);
    const D3D12_CONSTANT_BUFFER_VIEW_DESC view{reinterpret_cast<std::uint64_t>(pool + 0x20), 0x60};
    using CreateView = void(__stdcall*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, std::size_t);
    call<CreateView>(device, 17, &view, start);
    const auto* raw = reinterpret_cast<const std::uint32_t*>(start);
    CHECK_EQ(std::uint64_t{raw[0]} | (std::uint64_t{raw[1] & 0xffff} << 32), buffer->GetGPUVirtualAddress() + 0x20);
    CHECK_EQ(raw[2], 0x60u);

    using Copy = void(__stdcall*)(void*, UINT, std::size_t, std::size_t, std::int32_t);
    call<Copy>(device, 24, 1u, start + 32, start, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CHECK(std::equal(raw, raw + 8, raw + 8));
    call<CreateView>(device, 17, nullptr, start);
    CHECK(std::all_of(raw, raw + 8, [](std::uint32_t word) { return word == 0; }));
    CHECK_EQ(raw[10], 0x60u);
    call<Release>(heap, 2);
    CHECK_EQ(xc::d3d12x::native_cpu_descriptor(start), start);
    buffer->Release();
    call<Release>(device, 2);
}

// ---- Round 2: shaders, lists, views (unit + GPU) ---------------------------------

#include "core/shader.h"

#include <d3dcompiler.h>

namespace {

void set32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v) { std::memcpy(&b[at], &v, 4); }
void set64(std::vector<std::uint8_t>& b, std::size_t at, std::uint64_t v) { std::memcpy(&b[at], &v, 8); }
constexpr std::uint64_t kAbsent = 0xdeadbeefdeadbeefull;

// v0 = 1.0, v1 = literal 0.25, v2 = 0.5, v3 = v0; export v0..v3 to MRT0; endpgm.
std::vector<std::uint8_t> constant_pixel_fixture() {
    const std::uint32_t instructions[] = {0xd5800000, 0x02010080, 0x7e0002f2, 0x7e0202ff, 0x3e800000,
                                          0x7e0402f0, 0x7e060300, 0xf800080f, 0x03020100, 0xbf810000};
    const std::size_t code_offset = 0x90, code_bytes = sizeof instructions, payload = code_offset + code_bytes, at = 48;
    std::vector<std::uint8_t> dxil(at + 16 + payload);
    std::memcpy(&dxil[24], "XDAT", 4);
    set32(dxil, 28, 1);
    set32(dxil, 36, 12);
    set32(dxil, 40, static_cast<std::uint32_t>(at));
    set32(dxil, 44, static_cast<std::uint32_t>(16 + payload));
    std::memcpy(&dxil[at], "FSSM", 4);
    set32(dxil, at + 4, 0x101);
    set64(dxil, at + 8, payload);
    set64(dxil, at + 16, 6);
    for (std::size_t field : {8, 16, 24, 32, 40, 48, 72, 96}) set64(dxil, at + 16 + field, kAbsent);
    set64(dxil, at + 16 + 0x30, 0x78);
    set64(dxil, at + 16 + 0x78, code_offset);
    set64(dxil, at + 16 + 0x80, code_bytes);
    set32(dxil, at + 16 + 0x8c, 32);
    for (std::size_t i = 0; i < std::size(instructions); ++i) set32(dxil, at + 16 + code_offset + i * 4, instructions[i]);
    return dxil;
}

std::uint32_t bits(float f) {
    std::uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

}  // namespace

TEST(lowers_a_constant_export_and_refuses_uninitialized_or_unsupported_code) {
    std::vector<xc::shader::Program> programs;
    CHECK(xc::shader::native_programs(constant_pixel_fixture(), programs) == nullptr);
    auto program = programs.back();
    std::uint32_t color[4];
    CHECK(xc::shader::constant_pixel_export(program.code, color).empty());
    CHECK(color[0] == bits(1.0f) && color[1] == bits(0.25f) && color[2] == bits(0.5f) && color[3] == bits(1.0f));
    std::string text;
    set32(program.code, 32, 0x03028100);
    CHECK(!program.constant_pixel_hlsl(text) && text == "export reads an unknown vector register");
    set32(program.code, 0, 0xbf820000);
    CHECK(!program.constant_pixel_hlsl(text) && text == "unsupported RDNA2 pixel instruction 0xbf820000 at byte 0x0");
    const std::uint8_t nop[] = {0x00, 0x00, 0x80, 0xd5};
    CHECK_EQ(xc::shader::constant_pixel_export(nop, color), std::string("truncated VOP3 v_nop"));
}

TEST(distinguishes_pc_bitcode_from_xbox_nobc_and_rejects_bad_offsets) {
    std::vector<std::uint8_t> bytes(72);
    std::memcpy(&bytes[0], "DXBC", 4);
    set32(bytes, 24, 72);
    set32(bytes, 28, 1);
    set32(bytes, 32, 36);
    std::memcpy(&bytes[36], "DXIL", 4);
    set32(bytes, 40, 28);
    std::memcpy(&bytes[52], "DXIL", 4);
    set32(bytes, 60, 16);
    set32(bytes, 64, 4);
    std::memcpy(&bytes[68], "BC\xc0\xde", 4);
    CHECK(std::holds_alternative<xc::shader::Pc>(xc::shader::classify(bytes)));
    std::memcpy(&bytes[68], "NOBC", 4);
    CHECK(std::holds_alternative<xc::shader::Xbox>(xc::shader::classify(bytes)));
    set32(bytes, 32, 0xffffffff);
    CHECK(std::holds_alternative<xc::shader::Invalid>(xc::shader::classify(bytes)));
}

TEST(reads_a_compressed_native_program_and_rejects_corruption) {
    const std::size_t payload = 0x98;
    std::vector<std::uint8_t> fssm(16 + payload, 0xff);
    std::memcpy(&fssm[0], "FSSM", 4);
    set32(fssm, 4, 0x101);
    set64(fssm, 8, payload);
    set64(fssm, 16, 6);
    for (std::size_t field : {8, 16, 24, 32, 40, 48, 72, 96}) set64(fssm, 16 + field, kAbsent);
    set64(fssm, 16 + 40, 0x78);
    set64(fssm, 16 + 0x78, 0x90);
    set64(fssm, 16 + 0x80, 8);
    set32(fssm, 16 + 0x8c, 32);
    const auto len = static_cast<std::uint16_t>(fssm.size()), nlen = static_cast<std::uint16_t>(~len);
    std::vector<std::uint8_t> zlib = {0x78, 0x01, 0x01, std::uint8_t(len), std::uint8_t(len >> 8), std::uint8_t(nlen),
                                      std::uint8_t(nlen >> 8)};
    zlib.insert(zlib.end(), fssm.begin(), fssm.end());
    const std::uint32_t adler = xc::shader::adler32(fssm);
    for (int s = 24; s >= 0; s -= 8) zlib.push_back(std::uint8_t(adler >> s));
    std::vector<std::uint8_t> dxil(72);
    std::memcpy(&dxil[24], "XDAT", 4);
    set32(dxil, 28, 1);
    set32(dxil, 36, 13);
    set32(dxil, 40, 48);
    set32(dxil, 44, static_cast<std::uint32_t>(24 + zlib.size()));
    std::memcpy(&dxil[48], "XBCH", 4);
    set32(dxil, 52, 3);
    set64(dxil, 56, zlib.size());
    set64(dxil, 64, fssm.size());
    dxil.insert(dxil.end(), zlib.begin(), zlib.end());
    std::vector<xc::shader::Program> programs;
    CHECK(xc::shader::native_programs(dxil, programs) == nullptr);
    CHECK(programs.size() == 1 && std::string_view(programs[0].stage) == "VS" && programs[0].wave_size == 32 &&
          programs[0].code == std::vector<std::uint8_t>(8, 0xff));
    dxil.back() ^= 1;
    programs.clear();
    CHECK_EQ(std::string(xc::shader::native_programs(dxil, programs)),
             std::string("XBCH expanded length or checksum mismatch"));
}
