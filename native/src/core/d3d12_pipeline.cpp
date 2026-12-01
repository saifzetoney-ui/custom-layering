// Pipeline state on the Xbox device: slots 57, 62, 67 and 86. Port of the
// pipeline section of src/d3d12x.rs. PC shaders pass through; Xbox native
// shaders are refused with E_NOTIMPL until translation covers them
// (XBOX_COMPAT_TRACE_PSO=1 lists their programs and the first unsupported
// RDNA2 instruction).
#include "core/d3d12_device.h"
#include "core/d3d12_translate.h"
#include "core/shader.h"
#include "core/config.h"
#include "core/process.h"
#include "core/text.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>

namespace xc::d3d12x {

namespace {

constexpr std::size_t kPipelineStateSlots = 16;
constexpr std::size_t kMaxShaderBytes = 16u * 1024 * 1024;

bool tracing() {
    static const bool on = [] {
        wchar_t value[2];
        const bool legacy = GetEnvironmentVariableW(L"XBOX_COMPAT_TRACE_PSO", value, 2) != 0 ||
                            GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        return config::get_bool("Debug", "TracePSO", legacy);
    }();
    return on;
}

constexpr std::size_t round_up(std::size_t value, std::size_t to) { return (value + to - 1) / to * to; }

// (stride, payload offset, is shader) of one stream subobject. The pair is
// pointer-aligned while its payload keeps natural C alignment.
template <class T>
constexpr std::tuple<std::size_t, std::size_t, bool> layout(bool is_shader) {
    const std::size_t payload = round_up(sizeof(std::int32_t), alignof(T));
    return {round_up(payload + sizeof(T), alignof(void*)), payload, is_shader};
}

std::optional<std::tuple<std::size_t, std::size_t, bool>> subobject_layout(std::int32_t kind) {
    switch (static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(kind)) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            return layout<D3D12_SHADER_BYTECODE>(true);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return layout<void*>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return layout<D3D12_STREAM_OUTPUT_DESC>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return layout<D3D12_BLEND_DESC>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return layout<D3D12_RASTERIZER_DESC>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: return layout<D3D12_RASTERIZER_DESC1>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: return layout<D3D12_RASTERIZER_DESC2>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return layout<D3D12_DEPTH_STENCIL_DESC>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return layout<D3D12_DEPTH_STENCIL_DESC1>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: return layout<D3D12_DEPTH_STENCIL_DESC2>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return layout<D3D12_INPUT_LAYOUT_DESC>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return layout<D3D12_RT_FORMAT_ARRAY>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return layout<DXGI_SAMPLE_DESC>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return layout<D3D12_CACHED_PIPELINE_STATE>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return layout<D3D12_VIEW_INSTANCING_DESC>(false);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            return layout<std::uint32_t>(false);
        default: return std::nullopt;
    }
}

// [Debug] DumpShaders: writes each Xbox DXIL part the title creates to
// game-run\shaders\<fnv1a64>.dxil (once per part), the corpus the lifter is
// measured on. The whole part keeps the native programs with their FSSM
// records: wave size, root layout and used-resource tables.
void dump_programs(std::span<const std::uint8_t> dxil) {
    static const bool on = config::get_bool("Debug", "DumpShaders", false);
    if (!on) return;
    const auto run_dir = process::run_dir();
    if (!run_dir) return;
    const auto folder = *run_dir / L"shaders";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    static std::mutex lock;
    static std::set<std::uint64_t> written;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (std::uint8_t byte : dxil) hash = (hash ^ byte) * 0x100000001b3ull;
    {
        std::lock_guard guard(lock);
        if (!written.insert(hash).second) return;
    }
    const auto path = folder / std::format(L"{:016x}.dxil", hash);
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(dxil.data()),
                                                static_cast<std::streamsize>(dxil.size()));
}

// S_OK for a PC shader (or none), E_NOTIMPL for Xbox native code, E_INVALIDARG otherwise.
HRESULT check_shader(const void* address, std::size_t len) {
    if (len == 0 && !address) return S_OK;
    if (len > kMaxShaderBytes || !is_readable_cpu_range(reinterpret_cast<std::uint64_t>(address), len)) return E_INVALIDARG;
    const auto classified = shader::classify({static_cast<const std::uint8_t*>(address), len});
    if (std::holds_alternative<shader::Pc>(classified)) return S_OK;
    if (const auto* invalid = std::get_if<shader::Invalid>(&classified)) {
        eprintln("D3D12: rejected shader container: {}", invalid->reason);
        return E_INVALIDARG;
    }
    dump_programs(std::get<shader::Xbox>(classified).dxil);
    if (tracing()) {
        std::vector<shader::Program> programs;
        if (const char* error = shader::native_programs(std::get<shader::Xbox>(classified).dxil, programs)) {
            eprintln("D3D12: could not read Xbox native shaders: {}", error);
        } else {
            for (const auto& program : programs) {
                eprintln("D3D12: Xbox native shader Program {{ stage: \"{}\", wave_size: {}, bytes: {} }}", program.stage,
                         program.wave_size, program.code.size());
                if (std::string_view(program.stage) == "PS") {
                    std::string text;
                    const bool ok = program.constant_pixel_hlsl(text);
                    eprintln("D3D12: constant pixel lowering: {}", ok ? "Ok(())" : std::format("Err(\"{}\")", text));
                }
            }
        }
    }
    return E_NOTIMPL;
}

HRESULT check_stream(const std::uint8_t* stream, std::size_t size) {
    if (size > 65536 || reinterpret_cast<std::uintptr_t>(stream) % alignof(void*) != 0 ||
        !is_readable_cpu_range(reinterpret_cast<std::uint64_t>(stream), size))
        return E_INVALIDARG;
    bool unsupported_shader = false;
    for (std::size_t offset = 0; offset < size;) {
        if (size - offset < sizeof(std::int32_t)) return E_INVALIDARG;
        const std::uint8_t* item = stream + offset;
        const auto kind = static_cast<std::int32_t>(read32(item));
        const auto entry = subobject_layout(kind);
        if (!entry) return E_NOTIMPL;
        const auto [stride, payload, is_shader] = *entry;
        if (stride > size - offset) return E_INVALIDARG;
        if (is_shader) {
            D3D12_SHADER_BYTECODE code;
            std::memcpy(&code, item + payload, sizeof code);
            const HRESULT hr = check_shader(code.pShaderBytecode, code.BytecodeLength);
            if (hr == E_NOTIMPL) unsupported_shader = true;
            else if (FAILED(hr)) return hr;
        }
        offset += stride;
    }
    return unsupported_shader ? E_NOTIMPL : S_OK;
}

void* wrap(ComPtr<ID3D12PipelineState> pso, std::shared_ptr<const Translation> translation = nullptr,
           std::shared_ptr<GraphicsTranslation> graphics = nullptr) {
    com::Iid iid;
    std::memcpy(iid.data(), &__uuidof(ID3D12PipelineState), 16);
    return com::Object<PipelineState>::create_for(pipeline_state_vtable(), "ID3D12PipelineStateX", iid,
                                                 PipelineState{std::move(pso), std::move(translation), std::move(graphics)});
}

// A console compute shader becomes a translated PC pipeline (d3d12_translate.cpp).
HRESULT translated_compute(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, void** out) {
    ComPtr<ID3D12PipelineState> pso;
    std::shared_ptr<const Translation> translation;
    std::string why;
    if (const HRESULT hr = translate_compute(device(self), desc, pso, translation, why); FAILED(hr)) return hr;
    *out = wrap(std::move(pso), std::move(translation));
    return S_OK;
}

// The compute shader of a pipeline stream holding no other shader stage.
std::optional<D3D12_SHADER_BYTECODE> stream_compute_shader(const std::uint8_t* stream, std::size_t size) {
    std::optional<D3D12_SHADER_BYTECODE> cs;
    for (std::size_t offset = 0; offset + sizeof(std::int32_t) <= size;) {
        const std::uint8_t* item = stream + offset;
        const auto kind = static_cast<std::int32_t>(read32(item));
        const auto entry = subobject_layout(kind);
        if (!entry) return std::nullopt;
        const auto [stride, payload, is_shader] = *entry;
        if (is_shader) {
            D3D12_SHADER_BYTECODE code;
            std::memcpy(&code, item + payload, sizeof code);
            if (kind != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) {
                if (code.BytecodeLength) return std::nullopt;
            } else {
                cs = code;
            }
        }
        offset += stride;
    }
    return cs;
}

// Slot 62 (+0x1f0), CreateComputePipelineStateX(const D3D12_COMPUTE_PIPELINE_STATE_DESC*,
// u64, u64, REFIID, void**) (site 0x14247fe66).
HRESULT __stdcall create_compute_pipeline_state_x(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                  std::uint64_t, std::uint64_t, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !iid) return E_POINTER;
    if (*iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    const HRESULT checked = check_shader(desc->CS.pShaderBytecode, desc->CS.BytecodeLength);
    if (checked == E_NOTIMPL) return translated_compute(self, *desc, out);
    if (FAILED(checked)) return checked;
    ComPtr<ID3D12PipelineState> pso;
    if (const HRESULT hr = device(self).pc->CreateComputePipelineState(desc, IID_PPV_ARGS(&pso)); FAILED(hr)) return hr;
    *out = wrap(std::move(pso));
    return S_OK;
}

// [Debug] DumpPipelines: the first 256 DeserializeGraphicsPipelineStateX
// descriptions, each to game-run\pipelines\<n>.bin: the 33 description words
// (root signature; packet and metadata pointer/size; per stage PS VS GS ES HS
// LS FS code and metadata pointer/size), then every part as a u64 size and
// its bytes (size 0 when absent or unreadable).
void dump_graphics_description(const std::uint64_t* desc, std::uint32_t n) {
    static const bool on = config::get_bool("Debug", "DumpPipelines", false);
    if (!on || n >= 256 || !is_readable_cpu_range(reinterpret_cast<std::uint64_t>(desc), 33 * 8)) return;
    const auto run_dir = process::run_dir();
    if (!run_dir) return;
    const auto folder = *run_dir / L"pipelines";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    std::ofstream out(folder / std::format(L"{:04}.bin", n), std::ios::binary);
    out.write(reinterpret_cast<const char*>(desc), 33 * 8);
    const auto part = [&](std::uint64_t at, std::uint64_t size) {
        const bool ok = at && size && size <= (16u << 20) && is_readable_cpu_range(at, size);
        const std::uint64_t written = ok ? size : 0;
        out.write(reinterpret_cast<const char*>(&written), 8);
        if (ok) out.write(reinterpret_cast<const char*>(at), static_cast<std::streamsize>(size));
    };
    part(desc[1], desc[2]);
    part(desc[3], desc[4]);
    for (int stage = 0; stage < 7; ++stage) {
        part(desc[5 + 4 * stage], desc[6 + 4 * stage]);
        part(desc[7 + 4 * stage], desc[8 + 4 * stage]);
    }
}

// Slot 57 at 0x142477578 walks pipeline records and skips those that cannot
// be loaded. The embedded Xbox pipeline format is unsupported.
HRESULT __stdcall load_graphics_cache(void* self, const std::uint64_t* desc, const GUID* iid, void** out) {
    if (!out || !desc || !iid) return E_POINTER;
    *out = nullptr;
    if (*iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    // Counted and sampled: the record layout is still being learned.
    static std::atomic<std::uint32_t> calls{0};
    const std::uint32_t n = calls.fetch_add(1);
    dump_graphics_description(desc, n);
    std::string why;
    if (auto graphics = translate_graphics(device(self), desc, why)) {
        *out = wrap(nullptr, nullptr, std::move(graphics));
        return S_OK;
    }
    if (n < 4 && is_readable_cpu_range(reinterpret_cast<std::uint64_t>(desc), 0x40)) {
        std::string words;
        for (int i = 0; i < 8; ++i) words += std::format(" {:#x}", desc[i]);
        eprintln("D3D12: slot 57 graphics pipeline record #{}:{} ({})", n + 1, words, why);
    } else if ((n & (n - 1)) == 0) {
        eprintln("D3D12: slot 57 declined {} graphics pipeline records ({})", n + 1, why);
    }
    return E_NOTIMPL;
}

// Slot 55 (+0x1b8): a variant of a pipeline with state overrides,
// (base pipeline, override count, overrides, REFIID, void**). The title calls
// it from its pipeline cache at 0x14247a5c2 when a cached pipeline is needed
// under another variant key, and checks the HRESULT. Translated pipelines are
// made per draw from the bound targets, so the variant shares the base's
// translation; the override records are logged until they are decoded.
HRESULT __stdcall create_pipeline_variant(void*, void* base, UINT count, const std::uint8_t* overrides, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!iid || *iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    if (!is_wrapped_pipeline(base)) return E_INVALIDARG;
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 6 && overrides && is_readable_cpu_range(reinterpret_cast<std::uint64_t>(overrides), 0x60)) {
        std::string bytes;
        for (int i = 0; i < 0x60; i += 4) bytes += std::format(" {:08x}", read32(overrides + i));
        eprintln("D3D12: slot 55 pipeline variant ({} overrides):{}", count, bytes);
    }
    const auto& state = com::Object<PipelineState>::get(base).value;
    *out = wrap(state.pc, state.translation, state.graphics);
    return S_OK;
}

// Slot 67 (+0x218), cached pipeline load (desc, REFIID, void**) (site
// 0x1424800d5). E_NOTIMPL makes 0x14247fe39 fall back cleanly to slot 62.
HRESULT __stdcall load_cached_pipeline_state(void*, const void*, const GUID*, void** out) {
    if (out) *out = nullptr;
    return E_NOTIMPL;
}

void log_info_queue(ID3D12Device* pc) {
    ComPtr<ID3D12InfoQueue> queue;
    if (FAILED(pc->QueryInterface(IID_PPV_ARGS(&queue)))) return;
    const UINT64 count = std::min<UINT64>(queue->GetNumStoredMessages(), 16);
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T len = 0;
        if (FAILED(queue->GetMessage(i, nullptr, &len)) || len == 0) continue;
        std::vector<std::uint8_t> buffer(len);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
        if (SUCCEEDED(queue->GetMessage(i, message, &len))) eprintln("  D3D12InfoQueue[{}]: {}", i, message->pDescription);
    }
    queue->ClearStoredMessages();
}

// Slot 86, CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID,
// void**) (site 0x142479a87; stream builder at 0x14086f090).
HRESULT __stdcall create_pipeline_state(void* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, const GUID* iid,
                                        void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !iid) return E_POINTER;
    if (*iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    if (const HRESULT hr = check_stream(static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream),
                                        desc->SizeInBytes);
        FAILED(hr)) {
        // A compute-only stream with a console shader is translated like slot 62.
        if (hr == E_NOTIMPL) {
            static std::atomic<std::uint32_t> graphics{0};
            const std::uint32_t n = graphics.fetch_add(1);
            if (n < 4 || (n & (n - 1)) == 0) {
                std::string kinds;
                const auto* stream = static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream);
                for (std::size_t offset = 0; offset + 4 <= desc->SizeInBytes;) {
                    const auto kind = static_cast<std::int32_t>(read32(stream + offset));
                    const auto entry = subobject_layout(kind);
                    if (!entry) break;
                    kinds += std::format(" {}", kind);
                    offset += std::get<0>(*entry);
                }
                eprintln("D3D12: slot 86 console pipeline stream #{} (subobjects{})", n + 1, kinds);
            }
        }
        if (hr == E_NOTIMPL)
            if (const auto cs = stream_compute_shader(static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream), desc->SizeInBytes)) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
                compute.CS = *cs;
                return translated_compute(self, compute, out);
            }
        return hr;
    }
    ID3D12Device* pc = device(self).pc.Get();
    if (const HRESULT removed = pc->GetDeviceRemovedReason(); FAILED(removed))
        eprintln("D3D12: device already removed before slot 86: 0x{:08x}", static_cast<std::uint32_t>(removed));
    ComPtr<ID3D12Device2> device2;
    if (const HRESULT hr = pc->QueryInterface(IID_PPV_ARGS(&device2)); FAILED(hr)) return hr;
    ComPtr<ID3D12PipelineState> pso;
    if (const HRESULT hr = device2->CreatePipelineState(desc, IID_PPV_ARGS(&pso)); FAILED(hr)) {
        log_info_queue(pc);
        eprintln("D3D12: slot 86 CreatePipelineState failed: 0x{:08x} (removed=0x{:08x})", static_cast<std::uint32_t>(hr),
                 static_cast<std::uint32_t>(pc->GetDeviceRemovedReason()));
        return hr;
    }
    *out = wrap(std::move(pso));
    return S_OK;
}

}  // namespace

const std::uintptr_t* pipeline_state_vtable() {
    static const std::uintptr_t* table = com::vtable<PipelineState>("ID3D12PipelineStateX", kPipelineStateSlots, {});
    return table;
}

bool is_wrapped_pipeline(void* wrapped) {
    return is_readable_cpu_range(reinterpret_cast<std::uint64_t>(wrapped), sizeof(void*)) &&
           *static_cast<const std::uintptr_t* const*>(wrapped) == pipeline_state_vtable();
}

std::shared_ptr<GraphicsTranslation> pipeline_graphics(void* wrapped) {
    if (!is_wrapped_pipeline(wrapped)) return nullptr;
    return com::Object<PipelineState>::get(wrapped).value.graphics;
}

std::shared_ptr<const Translation> pipeline_translation(void* wrapped) {
    if (!is_readable_cpu_range(reinterpret_cast<std::uint64_t>(wrapped), sizeof(void*)) ||
        *static_cast<const std::uintptr_t* const*>(wrapped) != pipeline_state_vtable())
        return nullptr;
    return com::Object<PipelineState>::get(wrapped).value.translation;
}

ID3D12PipelineState* native_pipeline(void* wrapped) {
    if (!is_readable_cpu_range(reinterpret_cast<std::uint64_t>(wrapped), sizeof(void*)) ||
        *static_cast<const std::uintptr_t* const*>(wrapped) != pipeline_state_vtable())
        return nullptr;
    return com::Object<PipelineState>::get(wrapped).value.pc.Get();
}

Slots pipeline_slots() {
    return {
        {55, com::fn(&create_pipeline_variant)},
        {57, com::fn(&load_graphics_cache)},
        {62, com::fn(&create_compute_pipeline_state_x)},
        {67, com::fn(&load_cached_pipeline_state)},
        {86, com::fn(&create_pipeline_state)},
    };
}

}  // namespace xc::d3d12x
