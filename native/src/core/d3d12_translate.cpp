#include "core/d3d12_translate.h"
#include "core/config.h"

#include "core/process.h"
#include "core/text.h"
#include "shader/dxc.h"
#include "shader/ir.h"

#include <algorithm>
#include <array>
#include <thread>
#include <functional>
#include <deque>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>

namespace xc::d3d12x {

std::optional<UINT> descriptor_table_index(std::uint64_t gpu_base, UINT count, UINT increment,
                                           std::optional<std::uint64_t> xbox_base, std::uint64_t handle) {
    if (!gpu_base || !increment) return std::nullopt;
    const auto index_at = [&](std::uint64_t offset) -> std::optional<UINT> {
        if (offset % increment || offset / increment >= count) return std::nullopt;
        return static_cast<UINT>(offset / increment);
    };
    if (handle >= gpu_base)
        if (const auto index = index_at(handle - gpu_base)) return index;
    if (xbox_base)
        if (const auto index = index_at(handle - *xbox_base)) return index;
    if (handle > UINT32_MAX) return std::nullopt;
    const auto low = static_cast<std::uint32_t>(xbox_base.value_or(gpu_base));
    return index_at(static_cast<std::uint32_t>(handle) - low);
}

namespace {

// Bump when the lowering changes what it emits: it keys the disk cache.
constexpr std::uint32_t kLoweringVersion = 1;
constexpr UINT kRootBufferRing = 32768;
// Per-draw runtime tables (vertex buffers, root views) in descriptor memory:
// 256-byte tables of 16-byte buffer descriptors after the heap's descriptors.
constexpr std::uint32_t kTableBytes = 256, kTables = 16384;

std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes, std::uint64_t hash = 0xcbf29ce484222325ull) {
    for (std::uint8_t byte : bytes) hash = (hash ^ byte) * 0x100000001b3ull;
    return hash;
}

// ---- pipelines --------------------------------------------------------------

struct Compiled {
    std::vector<std::uint8_t> dxil;
    shader::hlsl::Interface contract;
};

std::optional<std::filesystem::path> cache_path(std::uint64_t key, const std::filesystem::path& override_folder = {}) {
    std::filesystem::path folder = override_folder;
    if (folder.empty()) {
        const auto run_dir = process::run_dir();
        if (!run_dir) return std::nullopt;
        folder = *run_dir / L"shader-cache";
    }
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    return folder / std::format(L"{:016x}.xcs", key);
}

// File: "XCS1", version, wave size, threads[3], LDS bytes, user SGPRs, root
// constants, root buffer count and bytes, DXIL size and bytes.
std::optional<Compiled> read_cache(std::uint64_t key, const std::filesystem::path& folder = {}) {
    const auto path = cache_path(key, folder);
    if (!path) return std::nullopt;
    std::ifstream in(*path, std::ios::binary);
    if (!in) return std::nullopt;
    const auto u32 = [&] {
        std::uint32_t v = 0;
        in.read(reinterpret_cast<char*>(&v), 4);
        return v;
    };
    if (u32() != 0x31534358 || u32() != kLoweringVersion) return std::nullopt;
    Compiled c;
    c.contract.wave_size = u32();
    for (auto& t : c.contract.threads) t = u32();
    c.contract.lds_bytes = u32();
    c.contract.user_sgprs = u32();
    c.contract.root_constants = u32();
    c.contract.root_buffers.resize(std::min<std::uint32_t>(u32(), 64));
    in.read(reinterpret_cast<char*>(c.contract.root_buffers.data()), static_cast<std::streamsize>(c.contract.root_buffers.size()));
    const std::uint32_t size = u32();
    if (!in || size == 0 || size > (64u << 20)) return std::nullopt;
    c.dxil.resize(size);
    in.read(reinterpret_cast<char*>(c.dxil.data()), size);
    if (!in) return std::nullopt;
    return c;
}

void write_cache(std::uint64_t key, const Compiled& c, const std::filesystem::path& folder = {}) {
    const auto path = cache_path(key, folder);
    if (!path) return;
    std::ofstream out(*path, std::ios::binary);
    const auto u32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
    u32(0x31534358), u32(kLoweringVersion), u32(c.contract.wave_size);
    for (auto t : c.contract.threads) u32(t);
    u32(c.contract.lds_bytes), u32(c.contract.user_sgprs), u32(c.contract.root_constants);
    u32(static_cast<std::uint32_t>(c.contract.root_buffers.size()));
    out.write(reinterpret_cast<const char*>(c.contract.root_buffers.data()), static_cast<std::streamsize>(c.contract.root_buffers.size()));
    u32(static_cast<std::uint32_t>(c.dxil.size()));
    out.write(reinterpret_cast<const char*>(c.dxil.data()), static_cast<std::streamsize>(c.dxil.size()));
}

// The cache key of a console shader part: its bytes and the lowering version.
std::uint64_t part_key(std::span<const std::uint8_t> part) {
    const std::uint32_t version = kLoweringVersion;
    return fnv1a64(part, fnv1a64({reinterpret_cast<const std::uint8_t*>(&version), 4}));
}

// Lifts, lowers and compiles a console compute program.
std::optional<Compiled> build(const shader::Program& program, std::string& failure, bool isolated) {
    std::vector<std::uint32_t> words(program.code.size() / 4);
    std::memcpy(words.data(), program.code.data(), words.size() * 4);
    shader::ir::Program lifted;
    shader::ir::Error error;
    shader::hlsl::Output lowered;
    if (!shader::ir::lift(words, {.wave64 = program.wave_size == 64, .vgprs = program.vgprs}, lifted, error)) {
        failure = std::format("lift at {:#x}: {}", error.offset, error.what);
        return std::nullopt;
    }
    if (!shader::hlsl::lower_compute(lifted, program, lowered)) {
        failure = std::format("lowering at {:#x}: {}", lowered.error_offset, lowered.error);
        return std::nullopt;
    }
    // Inside the title's process DXC runs in a child process (see dxc.h).
    // DXC can crash on some inputs and inside the title's process: compiles
    // run in a child process (see dxc.h) unless asked otherwise.
    const auto result = isolated ? shader::dxc::compile_isolated(lowered.source, L"main", L"cs_6_7")
                                 : shader::dxc::compile(lowered.source, L"main", L"cs_6_7");
    if (!result.ok) {
        failure = "DXC: " + result.messages.substr(0, result.messages.find('\n'));
        return std::nullopt;
    }
    return Compiled{result.dxil, lowered.contract};
}

// ---- descriptor shadowing -----------------------------------------------------

struct Record {
    enum Kind : std::uint8_t { None, Srv, Uav, Cbv } kind = None;
    bool has_desc = false;
    ID3D12Resource* resource = nullptr;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
};

struct alignas(32) GuestView {
    std::array<std::uint32_t, 8> words{};
};
constexpr std::uint32_t kGuestViewTag = 0x58564444;

struct VisibleView {
    std::array<std::uint32_t, 8> words{};
    std::uint32_t generation = 0;
    Record::Kind kind = Record::None;
};

struct HeapInfo {
    D3D12_DESCRIPTOR_HEAP_TYPE type{};
    UINT count = 0;
    bool visible = false;
    std::size_t cpu = 0;
    std::size_t guest_cpu = 0;
    std::uint64_t gpu = 0;
    std::optional<std::uint64_t> xbox_table_base;
    std::uint64_t xbox_cpu_base = 0;
    std::shared_ptr<VaMappings> va_mappings;
    UINT increment = 0;
    std::vector<Record> records;  // non-visible CBV/SRV/UAV heaps: copy sources
    std::vector<GuestView> guest_views;
    std::map<UINT, VisibleView> visible_views;
    std::uint32_t guest_view_cookie = 0;
    // Shader-visible CBV/SRV/UAV heaps.
    ComPtr<ID3D12DescriptorHeap> translated;
    std::size_t translated_cpu = 0;
    UINT translated_increment = 0;
    ComPtr<ID3D12Resource> memory;
    std::uint32_t* mapped = nullptr;
    std::mutex inline_lock;
    std::map<UINT, std::array<std::uint32_t, 4>> inline_buffers;
    std::atomic<std::uint32_t> ring{0};
    std::atomic<std::uint32_t> tables{0};
};

std::optional<UINT> table_index(const HeapInfo* heap, std::uint64_t handle) {
    return heap ? descriptor_table_index(heap->gpu, heap->count, heap->increment, heap->xbox_table_base, handle) : std::nullopt;
}

std::mutex g_lock;
std::map<std::size_t, std::shared_ptr<HeapInfo>> g_by_cpu;
std::map<ID3D12DescriptorHeap*, std::shared_ptr<HeapInfo>> g_by_heap;
std::atomic<std::uint32_t> g_next_view_cookie{1};

std::pair<std::shared_ptr<HeapInfo>, UINT> locate(std::size_t handle) {
    std::lock_guard guard(g_lock);
    auto it = g_by_cpu.upper_bound(handle);
    if (it == g_by_cpu.begin()) return {nullptr, 0};
    --it;
    const HeapInfo& h = *it->second;
    const auto offset = handle - it->first;
    if (!h.increment || offset % h.increment || offset / h.increment >= h.count) return {nullptr, 0};
    return {it->second, static_cast<UINT>(offset / h.increment)};
}

std::uint32_t element_bytes(const D3D12_SHADER_RESOURCE_VIEW_DESC& d) {
    if (d.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) return 4;
    if (d.Buffer.StructureByteStride) return d.Buffer.StructureByteStride;
    return dxgi_format_block(static_cast<std::uint32_t>(d.Format)).second;
}
std::uint32_t element_bytes(const D3D12_UNORDERED_ACCESS_VIEW_DESC& d) {
    if (d.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) return 4;
    if (d.Buffer.StructureByteStride) return d.Buffer.StructureByteStride;
    return dxgi_format_block(static_cast<std::uint32_t>(d.Format)).second;
}

// A raw view of [offset, offset + bytes) of `resource`, starting 16-byte
// aligned; returns the slack between the view start and `offset`.
std::uint32_t raw_view(ID3D12Device* pc, ID3D12Resource* resource, std::uint64_t offset, std::uint64_t bytes, bool uav,
                       D3D12_CPU_DESCRIPTOR_HANDLE at) {
    const std::uint64_t aligned = offset & ~15ull;
    const auto slack = static_cast<std::uint32_t>(offset - aligned);
    std::uint64_t elements = (slack + bytes + 3) / 4;
    if (resource) {
        const std::uint64_t width = resource->GetDesc().Width;
        elements = aligned < width ? std::min<std::uint64_t>(elements, (width - aligned) / 4) : 0;
    }
    if (uav) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
        d.Buffer = {aligned / 4, static_cast<UINT>(elements), 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
        pc->CreateUnorderedAccessView(elements ? resource : nullptr, nullptr, &d, at);
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        d.Buffer = {aligned / 4, static_cast<UINT>(elements), 0, D3D12_BUFFER_SRV_FLAG_RAW};
        pc->CreateShaderResourceView(elements ? resource : nullptr, &d, at);
    }
    return slack;
}

// The resource and offset behind a native GPU address.
std::optional<std::pair<ID3D12Resource*, std::uint64_t>> resource_at(std::uint64_t native, std::uint64_t bytes,
                                                                    const std::shared_ptr<VaMappings>& mappings) {
    if (!mappings) return std::nullopt;
    std::lock_guard guard(mappings->lock);
    for (const auto& m : mappings->entries)
        if (m.resource && m.contains_native(native, bytes)) {
            const std::uint64_t base = m.resource->GetGPUVirtualAddress();
            if (native >= base) return std::pair{m.resource.Get(), native - base};
        }
    return std::nullopt;
}

// Inline Xbox buffer descriptors bypass the Create*View hooks. For a known
// four-dword SRV/CBV table entry, resolve its 48-bit buffer address against
// a registered allocation and expose the same bytes via a PC raw SRV.
bool refresh_inline_buffer(ID3D12Device* device, HeapInfo& heap, UINT index) {
    std::array<std::uint32_t, 4> raw{};
    const auto at = heap.xbox_cpu_base + std::uint64_t{index} * heap.increment;
    if (!is_readable_cpu_range(at, sizeof raw)) return false;
    std::memcpy(raw.data(), reinterpret_cast<const void*>(at), sizeof raw);
    std::lock_guard guard(heap.inline_lock);
    const auto previous = heap.inline_buffers.find(index);
    if (previous != heap.inline_buffers.end() && previous->second == raw) return true;
    const D3D12_CPU_DESCRIPTOR_HANDLE dest{heap.translated_cpu + std::size_t{2} * index * heap.translated_increment};
    auto* words_at = heap.mapped + std::size_t{8} * index;
    const auto address = std::uint64_t{raw[0]} | (std::uint64_t{raw[1] & 0xffff} << 32);
    const auto stride = (raw[1] >> 16) & 0x3fff;
    const auto bytes = std::uint64_t{raw[2]} * std::max(stride, 1u);
    // See the RDNA2 ISA Buffer Resource Descriptor. Swizzled buffers and
    // sub-dword base addresses need separate lowering.
    const auto backing = (raw[3] >> 30) == 0 && (raw[1] & 0x80000000u) == 0 && address && address % 4 == 0 &&
        bytes && bytes <= UINT32_MAX ? resource_at(address, bytes, heap.va_mappings) : std::nullopt;
    if (!backing) {
        if (previous != heap.inline_buffers.end()) {
            raw_view(device, nullptr, 0, 4, false, dest);
            const std::uint32_t cleared[4] = {2 * index, 0, 0, 0};
            std::memcpy(words_at, cleared, sizeof cleared);
            heap.inline_buffers.erase(previous);
        }
        return false;
    }

    const auto slack = raw_view(device, backing->first, backing->second, bytes, false, dest);
    const std::uint32_t words[4] = {2 * index, stride << 16, static_cast<std::uint32_t>(bytes), slack};
    std::memcpy(words_at, words, sizeof words);
    heap.inline_buffers.insert_or_assign(index, raw);
    return true;
}

bool refresh_copied_view(HeapInfo& heap, UINT index, Record::Kind kind) {
    if (!heap.guest_view_cookie) return false;
    std::array<std::uint32_t, 4> key{};
    const auto at = heap.xbox_cpu_base + std::uint64_t{index} * heap.increment;
    if (!is_readable_cpu_range(at, sizeof key)) return false;
    std::memcpy(key.data(), reinterpret_cast<const void*>(at), sizeof key);
    if (key[0] != kGuestViewTag || key[1] != heap.guest_view_cookie) return false;

    std::lock_guard guard(heap.inline_lock);
    auto* words = heap.mapped + std::size_t{8} * index;
    const auto source = heap.visible_views.find(key[2]);
    if (source == heap.visible_views.end() || source->second.generation != key[3] || source->second.kind != kind) {
        std::fill_n(words, 8, 0u);
        heap.inline_buffers.erase(index);
        return false;
    }
    // Both entries use the same translated heap. Reuse the original view's
    // slot and metadata even though the game copied the CPU descriptor.
    std::memcpy(words, source->second.words.data(), sizeof source->second.words);
    heap.inline_buffers.erase(index);
    return true;
}

// Xbox RECTLIST is three vertices per rectangle. The generated stage emits
// the fourth corner and interpolants in the translated VS's output layout.
std::optional<D3D12_SHADER_BYTECODE> rectangle_geometry(const std::vector<std::uint32_t>& params, std::string& why) {
    static std::mutex lock;
    static std::map<std::vector<std::uint32_t>, shader::dxc::Result> compiled;
    std::lock_guard guard(lock);
    auto [entry, added] = compiled.try_emplace(params);
    if (added) {
        std::string hlsl = "struct Vertex { float4 pos : SV_Position;\n";
        for (const auto param : params) hlsl += std::format("    float4 attr{} : ATTR{};\n", param, param);
        hlsl += R"(};
[maxvertexcount(4)]
void main(triangle Vertex input[3], inout TriangleStream<Vertex> output) {
    float3 a = input[0].pos.xyz / input[0].pos.w;
    float3 b = input[1].pos.xyz / input[1].pos.w;
    float3 c = input[2].pos.xyz / input[2].pos.w;
    float2 ab = a.xy - b.xy;
    float2 bc = b.xy - c.xy;
    float2 ca = c.xy - a.xy;
    float ab2 = dot(ab, ab), bc2 = dot(bc, bc), ca2 = dot(ca, ca);
    // The corner opposite the diagonal is shared by the two short edges.
    uint corner = ab2 >= bc2 && ab2 >= ca2 ? 2 : (bc2 >= ca2 ? 0 : 1);
    Vertex origin = input[corner];
    Vertex next = input[(corner + 1) % 3];
    Vertex prev = input[(corner + 2) % 3];
    float originInvW = rcp(origin.pos.w);
    float nextInvW = rcp(next.pos.w);
    float prevInvW = rcp(prev.pos.w);
    float newW = rcp(nextInvW + prevInvW - originInvW);
    Vertex fourth;
    fourth.pos = float4((next.pos.xyz * nextInvW + prev.pos.xyz * prevInvW - origin.pos.xyz * originInvW) * newW, newW);
)";
        for (const auto param : params)
            hlsl += std::format("    fourth.attr{0} = (next.attr{0} * nextInvW + prev.attr{0} * prevInvW - origin.attr{0} * originInvW) * newW;\n", param);
        hlsl += R"(    output.Append(origin);
    output.Append(next);
    output.Append(prev);
    output.Append(fourth);
}
)";
        entry->second = process::run_dir() ? shader::dxc::compile_isolated(hlsl, L"main", L"gs_6_6") :
                                            shader::dxc::compile(hlsl, L"main", L"gs_6_6");
    }
    const auto& result = entry->second;
    if (!result.ok) {
        why = "rectangle-list geometry shader: " + result.messages.substr(0, result.messages.find('\n'));
        return std::nullopt;
    }
    return D3D12_SHADER_BYTECODE{result.dxil.data(), result.dxil.size()};
}

// Writes descriptor i of a shader-visible heap into its translation slots and descriptor memory.
void publish(ID3D12Device* pc, HeapInfo& h, UINT i, const Record& r) {
    if (!h.translated || !h.mapped) return;
    std::lock_guard guard(h.inline_lock);
    h.inline_buffers.erase(i);
    const D3D12_CPU_DESCRIPTOR_HANDLE primary{h.translated_cpu + std::size_t{2} * i * h.translated_increment};
    const D3D12_CPU_DESCRIPTOR_HANDLE typed{primary.ptr + h.translated_increment};
    std::array<std::uint32_t, 8> words{2 * i};
    switch (r.kind) {
        case Record::Srv:
            if (r.has_desc && r.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                const std::uint32_t element = element_bytes(r.srv);
                const std::uint64_t offset = r.srv.Buffer.FirstElement * element, bytes = std::uint64_t{r.srv.Buffer.NumElements} * element;
                words[3] = raw_view(pc, r.resource, offset, bytes, false, primary);
                pc->CreateShaderResourceView(r.resource, &r.srv, typed);
                words[1] = (element & 0x3fff) << 16, words[2] = static_cast<std::uint32_t>(bytes);
            } else {
                pc->CreateShaderResourceView(r.resource, r.has_desc ? &r.srv : nullptr, primary);
                pc->CreateShaderResourceView(r.resource, r.has_desc ? &r.srv : nullptr, typed);
            }
            break;
        case Record::Uav:
            if (r.has_desc && r.uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                const std::uint32_t element = element_bytes(r.uav);
                const std::uint64_t offset = r.uav.Buffer.FirstElement * element, bytes = std::uint64_t{r.uav.Buffer.NumElements} * element;
                words[3] = raw_view(pc, r.resource, offset, bytes, true, primary);
                D3D12_UNORDERED_ACCESS_VIEW_DESC own = r.uav;
                own.Buffer.CounterOffsetInBytes = 0;  // the counter is not shadowed
                pc->CreateUnorderedAccessView(r.resource, nullptr, &own, typed);
                words[1] = (element & 0x3fff) << 16, words[2] = static_cast<std::uint32_t>(bytes);
            } else {
                pc->CreateUnorderedAccessView(r.resource, nullptr, r.has_desc ? &r.uav : nullptr, primary);
                pc->CreateUnorderedAccessView(r.resource, nullptr, r.has_desc ? &r.uav : nullptr, typed);
            }
            break;
        case Record::Cbv: {
            const auto found = r.cbv.BufferLocation ? resource_at(r.cbv.BufferLocation, std::max<UINT>(r.cbv.SizeInBytes, 1), h.va_mappings) : std::nullopt;
            words[3] = raw_view(pc, found ? found->first : nullptr, found ? found->second : 0, r.cbv.SizeInBytes, false, primary);
            // Typed PC CBVs require 256-byte alignment. The translated raw
            // view above still sees the exact guest bytes at smaller offsets.
            const auto aligned = r.cbv.BufferLocation &&
                r.cbv.BufferLocation % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0 &&
                r.cbv.SizeInBytes % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0;
            pc->CreateConstantBufferView(aligned ? &r.cbv : nullptr, typed);
            words[1] = 4u << 16, words[2] = r.cbv.SizeInBytes;
            break;
        }
        case Record::None:
            raw_view(pc, nullptr, 0, 0, false, primary);
            raw_view(pc, nullptr, 0, 0, false, typed);
            words[0] = 0;
            break;
    }
    std::memcpy(h.mapped + std::size_t{8} * i, words.data(), sizeof words);
    if (h.guest_view_cookie) {
        auto& view = h.visible_views[i];
        view.words = words;
        view.kind = r.kind;
        GuestView guest{};
        guest.words = {kGuestViewTag, h.guest_view_cookie, i, ++view.generation};
        h.guest_views[i] = guest;
    }
}

void write_staged_view(HeapInfo& heap, UINT index, const Record& record) {
    heap.records[index] = record;
    if (heap.guest_views.empty()) return;

    GuestView view{};
    std::uint64_t address = 0, bytes = 0;
    if (record.kind == Record::Cbv) {
        address = record.cbv.BufferLocation;
        bytes = record.cbv.SizeInBytes;
    } else if (record.kind == Record::Srv && record.resource && record.has_desc &&
               record.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const auto element = element_bytes(record.srv);
        const auto base = record.resource->GetGPUVirtualAddress();
        if (element && base && record.srv.Buffer.FirstElement <= (UINT64_MAX - base) / element) {
            address = base + record.srv.Buffer.FirstElement * element;
            bytes = std::uint64_t{record.srv.Buffer.NumElements} * element;
        }
    }
    if (address && address < (1ull << 48) && bytes && bytes <= UINT32_MAX) {
        // RDNA2's linear buffer descriptor counts bytes when stride is zero.
        // The size and address are exact even when the PC CBV slot is null.
        view.words[0] = static_cast<std::uint32_t>(address);
        view.words[1] = static_cast<std::uint32_t>(address >> 32) & 0xffff;
        view.words[2] = static_cast<std::uint32_t>(bytes);
        view.words[3] = 0x30014fac;
    }
    heap.guest_views[index] = view;
}

void shadow(Device& dev, std::size_t dest, const Record& r) {
    const auto [heap, index] = locate(dest);
    if (!heap || heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
    if (heap->visible) publish(dev.pc.Get(), *heap, index, r);
    else write_staged_view(*heap, index, r);
}

}  // namespace

HRESULT translate_compute(Device& dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ComPtr<ID3D12PipelineState>& pso,
                          std::shared_ptr<const Translation>& translation, std::string& why) {
    const std::span<const std::uint8_t> bytes(static_cast<const std::uint8_t*>(desc.CS.pShaderBytecode), desc.CS.BytecodeLength);
    const auto classified = shader::classify(bytes);
    const auto* xbox = std::get_if<shader::Xbox>(&classified);
    if (!xbox) return why = "not a console shader", E_NOTIMPL;
    std::vector<shader::Program> programs;
    if (const char* error = shader::native_programs(xbox->dxil, programs)) return why = error, E_NOTIMPL;
    const auto program = std::find_if(programs.begin(), programs.end(), [](const shader::Program& p) { return std::string_view(p.stage) == "CS"; });
    if (program == programs.end()) return why = "no compute program", E_NOTIMPL;
    const std::uint64_t key = part_key(xbox->dxil);

    static std::mutex cache_lock;
    static std::map<std::uint64_t, std::shared_ptr<const Compiled>> compiled_cache;
    static std::map<std::uint64_t, std::string> failed;
    std::shared_ptr<const Compiled> compiled;
    {
        std::lock_guard guard(cache_lock);
        if (const auto f = failed.find(key); f != failed.end()) return why = f->second, E_NOTIMPL;
        if (const auto c = compiled_cache.find(key); c != compiled_cache.end()) compiled = c->second;
    }
    if (!compiled) {
        const auto start = std::chrono::steady_clock::now();
        auto entry = read_cache(key);
        const bool from_disk = entry.has_value();
        if (!entry) {
            eprintln("D3D12: compiling compute shader {:016x}", key);
            std::string failure;
            entry = build(*program, failure, true);
            if (!entry) {
                std::lock_guard guard(cache_lock);
                failed[key] = failure;
                eprintln("D3D12: compute shader {:016x} not translated: {}", key, failure);
                return why = failure, E_NOTIMPL;
            }
            write_cache(key, *entry);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        eprintln("D3D12: compute shader {:016x} translated ({}, {:.0f} ms, {} bytes of DXIL)", key, from_disk ? "cache" : "compiled",
                 ms, entry->dxil.size());
        compiled = std::make_shared<const Compiled>(std::move(*entry));
        std::lock_guard guard(cache_lock);
        compiled_cache[key] = compiled;
    }

    ComPtr<ID3D12RootSignature> root;
    if (const HRESULT hr = dev.pc->CreateRootSignature(0, compiled->dxil.data(), compiled->dxil.size(), IID_PPV_ARGS(&root)); FAILED(hr))
        return why = std::format("translated root signature: 0x{:08x}", static_cast<std::uint32_t>(hr)), E_NOTIMPL;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pc_desc{};
    pc_desc.pRootSignature = root.Get();
    pc_desc.CS = {compiled->dxil.data(), compiled->dxil.size()};
    pc_desc.NodeMask = desc.NodeMask;
    if (const HRESULT hr = dev.pc->CreateComputePipelineState(&pc_desc, IID_PPV_ARGS(&pso)); FAILED(hr))
        return why = std::format("translated pipeline: 0x{:08x}", static_cast<std::uint32_t>(hr)), E_NOTIMPL;
    auto t = std::make_shared<Translation>();
    t->root = root;
    t->contract = compiled->contract;
    t->layout = program->layout;
    t->key = key;
    std::set<std::uint8_t> samplers;
    for (const auto& u : program->used)
        if (u.kind == 1 && u.root == 3) samplers.insert(u.slot);
    t->sampler_tables.assign(samplers.begin(), samplers.end());
    translation = std::move(t);
    return S_OK;
}

bool prewarm_compute(std::span<const std::uint8_t> part, const std::filesystem::path& folder, std::string& why) {
    std::vector<shader::Program> programs;
    if (const char* error = shader::native_programs(part, programs)) return why = error, false;
    const auto program = std::find_if(programs.begin(), programs.end(), [](const shader::Program& p) { return std::string_view(p.stage) == "CS"; });
    if (program == programs.end()) return why = "no compute program", false;
    const std::uint64_t key = part_key(part);
    if (read_cache(key, folder)) return true;
    const auto entry = build(*program, why, true);
    if (!entry) return false;
    write_cache(key, *entry, folder);
    return true;
}

std::size_t heap_created(Device& dev, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC& desc, std::uint64_t xbox_cpu_base) {
    auto info = std::make_shared<HeapInfo>();
    info->type = desc.Type;
    info->count = desc.NumDescriptors;
    info->visible = (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    info->cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    info->increment = dev.pc->GetDescriptorHandleIncrementSize(desc.Type);
    const bool guest_views = desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        info->increment == sizeof(GuestView) && config::get_bool("Debug", "GuestStagingViews", false);
    if (guest_views && (!info->visible || xbox_cpu_base)) {
        info->guest_views.resize(desc.NumDescriptors);
        if (info->visible) info->guest_view_cookie = g_next_view_cookie.fetch_add(1);
    }
    info->guest_cpu = info->guest_views.empty() ? info->cpu : reinterpret_cast<std::size_t>(info->guest_views.data());
    if (info->visible) info->gpu = heap->GetGPUDescriptorHandleForHeapStart().ptr;
    // At 0x141cf3395 the title stores GPU-start minus the returned CPU-start.
    // Inline graphics recording adds that delta to its own CPU backing.
    // The title can pass either the full address or its low dword.
    if (info->gpu && xbox_cpu_base) {
        info->xbox_cpu_base = xbox_cpu_base;
        info->xbox_table_base = info->gpu - info->guest_cpu + xbox_cpu_base;
        eprintln("D3D12: Xbox descriptor table alias {:#x} for guest CPU heap {:#x}", *info->xbox_table_base, xbox_cpu_base);
    }
    info->va_mappings = dev.va_mappings;
    if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        if (!info->visible) {
            info->records.resize(desc.NumDescriptors);
        } else {
            const D3D12_DESCRIPTOR_HEAP_DESC translated{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * desc.NumDescriptors + 1 + kRootBufferRing,
                                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, desc.NodeMask};
            const UINT64 bytes = 32ull * desc.NumDescriptors + std::uint64_t{kTableBytes} * kTables;
            const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
            const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                             D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            if (FAILED(dev.pc->CreateDescriptorHeap(&translated, IID_PPV_ARGS(&info->translated))) ||
                FAILED(dev.pc->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(&info->memory))) ||
                FAILED(info->memory->Map(0, nullptr, reinterpret_cast<void**>(&info->mapped)))) {
                eprintln("D3D12: could not create the translation heap for a {}-descriptor heap", desc.NumDescriptors);
                info->translated.Reset();
            } else {
                info->translated_cpu = info->translated->GetCPUDescriptorHandleForHeapStart().ptr;
                info->translated_increment = dev.pc->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                std::memset(info->mapped, 0, static_cast<std::size_t>(bytes));
                raw_view(dev.pc.Get(), info->memory.Get(), 0, bytes, false,
                         {info->translated_cpu + std::size_t{2} * desc.NumDescriptors * info->translated_increment});
            }
        }
    }
    const auto cpu = info->guest_cpu;
    static const bool trace = config::get_bool("Debug", "TraceGraphicsTables", false);
    if (trace && info->type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        eprintln("D3D12: resource heap CPU {:#x} native {:#x} entries {:#x} visible {} guest backing {:#x}",
            cpu, info->cpu, info->count, info->visible, info->xbox_cpu_base);
    std::lock_guard guard(g_lock);
    g_by_cpu[cpu] = info;
    g_by_heap[heap] = std::move(info);
    return cpu;
}

void heap_destroyed(ID3D12DescriptorHeap* heap) {
    std::lock_guard guard(g_lock);
    const auto it = g_by_heap.find(heap);
    if (it == g_by_heap.end()) return;
    g_by_cpu.erase(it->second->guest_cpu);
    g_by_heap.erase(it);
}

std::size_t native_cpu_descriptor(std::size_t handle) {
    const auto [heap, index] = locate(handle);
    return heap ? heap->cpu + std::size_t{index} * heap->increment : handle;
}

void shadow_srv(Device& dev, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::size_t dest) {
    Record r;
    r.kind = Record::Srv;
    r.resource = resource;
    if (desc) r.srv = *desc, r.has_desc = true;
    shadow(dev, dest, r);
}

void shadow_uav(Device& dev, ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, std::size_t dest) {
    Record r;
    r.kind = Record::Uav;
    r.resource = resource;
    if (desc) r.uav = *desc, r.has_desc = true;
    shadow(dev, dest, r);
}

void shadow_cbv(Device& dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC* native, std::size_t dest) {
    Record r;
    r.kind = Record::Cbv;
    if (native) r.cbv = *native, r.has_desc = true;
    shadow(dev, dest, r);
}

void shadow_copy(Device& dev, UINT count, std::size_t dest, std::size_t source, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || count == 0) return;
    const auto [from, first] = locate(source);
    const auto [to, at] = locate(dest);
    if (!to || to->type != type) return;
    for (UINT k = 0; k < count; ++k) {
        const Record r = from && !from->visible && first + k < from->records.size() ? from->records[first + k] : Record{};
        if (at + k >= to->count) break;
        if (to->visible) publish(dev.pc.Get(), *to, at + k, r);
        else write_staged_view(*to, at + k, r);
    }
}

bool bind_translated(ID3D12GraphicsCommandList* list, const Translation& t, const RootArguments& args,
                     ID3D12DescriptorHeap* resources, ID3D12DescriptorHeap* samplers, std::string& why) {
    std::shared_ptr<HeapInfo> res, smp;
    {
        std::lock_guard guard(g_lock);
        if (resources)
            if (const auto f = g_by_heap.find(resources); f != g_by_heap.end()) res = f->second;
        if (samplers)
            if (const auto f = g_by_heap.find(samplers); f != g_by_heap.end()) smp = f->second;
    }
    if (!res || !res->translated) return why = "no translated CBV/SRV/UAV heap is bound", false;
    const std::uint32_t user = t.contract.user_sgprs;
    std::vector<std::uint32_t> c(t.contract.root_constants, 0);
    for (const auto& p : t.layout) {
        const std::uint32_t ud = p.user_data;
        if (ud >= user) continue;
        switch (p.type) {
            case 0: {
                const auto found = args.constants.find(p.slot);
                for (std::uint32_t k = 0; k < p.sgprs && ud + k < user; ++k)
                    if (found != args.constants.end())
                        if (const auto v = found->second.find(k); v != found->second.end()) c[ud + k] = v->second;
                break;
            }
            case 1: {
                const auto found = args.views.find(p.slot);
                if (found == args.views.end()) break;
                c[ud] = static_cast<std::uint32_t>(found->second.xbox);
                if (ud + 1 < user) c[ud + 1] = static_cast<std::uint32_t>(found->second.xbox >> 32);
                break;
            }
            case 3: {
                const auto found = args.tables.find(p.slot);
                if (found == args.tables.end()) break;  // an unbound table the program may not read
                const bool sampler = std::find(t.sampler_tables.begin(), t.sampler_tables.end(), p.slot) != t.sampler_tables.end();
                const auto& heap = sampler ? smp : res;
                if (!heap || !heap->gpu || found->second < heap->gpu ||
                    found->second >= heap->gpu + std::uint64_t{heap->count} * heap->increment)
                    return why = std::format("root table {} at {:#x} is outside the bound {} heap", p.slot, found->second,
                                             sampler ? "sampler" : "resource"),
                           false;
                const auto index = static_cast<std::uint32_t>((found->second - heap->gpu) / heap->increment);
                c[ud] = sampler ? kSamplerWindow + 16 * index : kResourceWindow + 32 * index;
                break;
            }
            case 5: c[ud] = kResourceWindow; break;
            case 6: c[ud] = kSamplerWindow; break;
            default: break;
        }
    }
    c[user] = 2 * res->count;
    c[user + 1] = kResourceWindow;
    c[user + 2] = kSamplerWindow;
    ComPtr<ID3D12Device> device;
    list->GetDevice(IID_PPV_ARGS(&device));
    for (std::size_t k = 0; k < t.contract.root_buffers.size(); ++k) {
        const std::uint32_t ud = t.contract.root_buffers[k];
        const shader::RootParam* param = nullptr;
        for (const auto& p : t.layout)
            if (p.type == 1 && p.user_data == ud) param = &p;
        const auto view = param ? args.views.find(param->slot) : args.views.end();
        if (view == args.views.end() || !view->second.native) return why = std::format("root buffer at user data {} is unbound or unmapped", ud), false;
        const auto found = resource_at(*view->second.native, 4, res->va_mappings);
        if (!found) return why = std::format("root buffer at {:#x} has no resource", *view->second.native), false;
        if (found->second % 16) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 4) eprintln("D3D12: root buffer at {:#x} is not 16-byte aligned; reads are shifted", *view->second.native);
        }
        const UINT slot = 2 * res->count + 1 + res->ring.fetch_add(1) % kRootBufferRing;
        raw_view(device.Get(), found->first, found->second, found->first->GetDesc().Width - found->second, false,
                 {res->translated_cpu + std::size_t{slot} * res->translated_increment});
        c[user + 3 + k] = slot;
    }
    ID3D12DescriptorHeap* heaps[2] = {res->translated.Get(), samplers};
    list->SetDescriptorHeaps(samplers ? 2 : 1, heaps);
    list->SetComputeRootSignature(t.root.Get());
    list->SetComputeRoot32BitConstants(0, static_cast<UINT>(c.size()), c.data(), 0);
    return true;
}

// ---- graphics pipelines -------------------------------------------------------

namespace {

// A console sampler descriptor as a root signature static sampler.
D3D12_STATIC_SAMPLER_DESC static_sampler_desc(const std::array<std::uint32_t, 4>& s, bool comparison, UINT reg,
                                              D3D12_SHADER_VISIBILITY visibility) {
    const auto bits = [](std::uint32_t w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); };
    static constexpr D3D12_TEXTURE_ADDRESS_MODE kAddress[8] = {
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,        D3D12_TEXTURE_ADDRESS_MODE_MIRROR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER,      D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE};
    const std::uint32_t mag = bits(s[2], 21, 20), min = bits(s[2], 23, 22), mip = bits(s[2], 27, 26);
    const std::uint32_t mode = bits(s[0], 30, 29);
    const std::uint32_t reduction = comparison ? 1 : mode == 1 ? 2 : mode == 2 ? 3 : 0;
    D3D12_STATIC_SAMPLER_DESC d{};
    if (mag >= 2 || min >= 2) d.Filter = static_cast<D3D12_FILTER>(0x55 | (reduction << 7));
    else d.Filter = static_cast<D3D12_FILTER>(((min & 1) << 4) | ((mag & 1) << 2) | (mip == 2 ? 1 : 0) | (reduction << 7));
    d.AddressU = kAddress[bits(s[0], 2, 0)];
    d.AddressV = kAddress[bits(s[0], 5, 3)];
    d.AddressW = kAddress[bits(s[0], 8, 6)];
    d.MipLODBias = static_cast<float>(static_cast<std::int32_t>(bits(s[2], 13, 0) << 18) >> 18) / 256.0f;
    d.MaxAnisotropy = 1u << std::min<std::uint32_t>(bits(s[0], 11, 9), 4);
    d.ComparisonFunc = comparison ? static_cast<D3D12_COMPARISON_FUNC>(bits(s[0], 14, 12) + 1) : D3D12_COMPARISON_FUNC_NEVER;
    const std::uint32_t border = bits(s[3], 31, 30);
    d.BorderColor = border == 2 ? D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE
                    : border == 1 ? D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK
                                  : D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    d.MinLOD = static_cast<float>(bits(s[1], 11, 0)) / 256.0f;
    d.MaxLOD = static_cast<float>(bits(s[1], 23, 12)) / 256.0f;
    d.ShaderRegister = reg;
    d.RegisterSpace = 1;
    d.ShaderVisibility = visibility;
    return d;
}

// Blend, depth-stencil and rasterizer state from the driver's register packet
// (docs/GRAPHICS-PIPELINES.md). Rasterizer state is not placed yet: no culling.
void decode_state(std::span<const std::uint8_t> packet, GraphicsTranslation& t) {
    const auto reg = [&](std::size_t at) { return at + 4 <= packet.size() ? read32(packet.data() + at) : 0u; };
    const auto bits = [](std::uint32_t w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); };
    static constexpr D3D12_BLEND kFactor[21] = {
        D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA,
        D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_DEST_COLOR,
        D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA,
        D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR, D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_INV_SRC1_COLOR,
        D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_INV_SRC1_ALPHA, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR};
    static constexpr D3D12_BLEND_OP kOp[5] = {D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_MIN,
                                              D3D12_BLEND_OP_MAX, D3D12_BLEND_OP_REV_SUBTRACT};
    const auto factor = [&](std::uint32_t f) { return f < 21 ? kFactor[f] : D3D12_BLEND_ONE; };
    const auto op = [&](std::uint32_t o) { return o < 5 ? kOp[o] : D3D12_BLEND_OP_ADD; };
    t.blend.IndependentBlendEnable = TRUE;
    const std::uint32_t mask = reg(0x0cc);  // CB_TARGET_MASK: a nibble per target
    for (int i = 0; i < 8; ++i) {
        const std::uint32_t b = reg(0x0d0 + 4 * i);
        auto& rt = t.blend.RenderTarget[i];
        rt.BlendEnable = bits(b, 30, 30);
        rt.SrcBlend = factor(bits(b, 4, 0));
        rt.BlendOp = op(bits(b, 7, 5));
        rt.DestBlend = factor(bits(b, 12, 8));
        const bool separate = bits(b, 29, 29);
        rt.SrcBlendAlpha = separate ? factor(bits(b, 20, 16)) : rt.SrcBlend;
        rt.BlendOpAlpha = separate ? op(bits(b, 23, 21)) : rt.BlendOp;
        rt.DestBlendAlpha = separate ? factor(bits(b, 28, 24)) : rt.DestBlend;
        // Alpha factors may not name colors on PC.
        const auto alpha = [](D3D12_BLEND f) {
            switch (f) {
                case D3D12_BLEND_SRC_COLOR: return D3D12_BLEND_SRC_ALPHA;
                case D3D12_BLEND_INV_SRC_COLOR: return D3D12_BLEND_INV_SRC_ALPHA;
                case D3D12_BLEND_DEST_COLOR: return D3D12_BLEND_DEST_ALPHA;
                case D3D12_BLEND_INV_DEST_COLOR: return D3D12_BLEND_INV_DEST_ALPHA;
                case D3D12_BLEND_SRC1_COLOR: return D3D12_BLEND_SRC1_ALPHA;
                case D3D12_BLEND_INV_SRC1_COLOR: return D3D12_BLEND_INV_SRC1_ALPHA;
                default: return f;
            }
        };
        rt.SrcBlendAlpha = alpha(rt.SrcBlendAlpha);
        rt.DestBlendAlpha = alpha(rt.DestBlendAlpha);
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = static_cast<UINT8>((mask >> (4 * i)) & 0xf);
    }
    // DB_DEPTH_CONTROL, DB_STENCIL_CONTROL, DB_STENCILREFMASK(_BF).
    const std::uint32_t dc = reg(0x0b8), sc = reg(0x0bc), ref = reg(0x0c0), ref_bf = reg(0x0c4);
    static constexpr D3D12_STENCIL_OP kStencil[10] = {
        D3D12_STENCIL_OP_KEEP,     D3D12_STENCIL_OP_ZERO,     D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_REPLACE,
        D3D12_STENCIL_OP_REPLACE,  D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT,
        D3D12_STENCIL_OP_INCR,     D3D12_STENCIL_OP_DECR};
    const auto sop = [&](std::uint32_t o) { return o < 10 ? kStencil[o] : D3D12_STENCIL_OP_KEEP; };
    t.depth.DepthEnable = bits(dc, 1, 1);
    t.depth.DepthWriteMask = bits(dc, 2, 2) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    t.depth.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(bits(dc, 6, 4) + 1);
    t.depth.StencilEnable = bits(dc, 0, 0);
    t.depth.StencilReadMask = static_cast<UINT8>(bits(ref, 15, 8));
    t.depth.StencilWriteMask = static_cast<UINT8>(bits(ref, 23, 16));
    t.depth.FrontFace = {sop(bits(sc, 3, 0)), sop(bits(sc, 11, 8)), sop(bits(sc, 7, 4)),
                         static_cast<D3D12_COMPARISON_FUNC>(bits(dc, 10, 8) + 1)};
    t.depth.BackFace = bits(dc, 7, 7) ? D3D12_DEPTH_STENCILOP_DESC{sop(bits(sc, 15, 12)), sop(bits(sc, 23, 20)), sop(bits(sc, 19, 16)),
                                                                   static_cast<D3D12_COMPARISON_FUNC>(bits(dc, 22, 20) + 1)}
                                      : t.depth.FrontFace;
    (void)ref_bf;
    t.raster.FillMode = D3D12_FILL_MODE_SOLID;
    t.raster.CullMode = D3D12_CULL_MODE_NONE;
    t.raster.DepthClipEnable = TRUE;
}

// File: "XGP1", version, then per stage (VS, PS): present flag, contract, DXIL.
void write_contract(std::ofstream& out, const shader::hlsl::Interface& c) {
    const auto u32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
    const auto bytes = [&](const auto& v, std::size_t each) {
        u32(static_cast<std::uint32_t>(v.size()));
        out.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(v.size() * each));
    };
    u32(c.wave_size), u32(c.user_sgprs), u32(c.root_constants), u32(c.targets), u32(c.writes_depth ? 1 : 0);
    bytes(c.root_buffers, 1), bytes(c.runtime_tables, 4), bytes(c.params, 4), bytes(c.immediate_samplers, 16), bytes(c.immediate_compare, 1);
}
bool read_contract(std::ifstream& in, shader::hlsl::Interface& c) {
    const auto u32 = [&] {
        std::uint32_t v = 0;
        in.read(reinterpret_cast<char*>(&v), 4);
        return v;
    };
    const auto bytes = [&](auto& v, std::size_t each) {
        const std::uint32_t n = std::min<std::uint32_t>(u32(), 4096);
        v.resize(n);
        in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n * each));
    };
    c.wave_size = u32(), c.user_sgprs = u32(), c.root_constants = u32(), c.targets = u32(), c.writes_depth = u32() != 0;
    bytes(c.root_buffers, 1), bytes(c.runtime_tables, 4), bytes(c.params, 4), bytes(c.immediate_samplers, 16), bytes(c.immediate_compare, 1);
    return static_cast<bool>(in);
}

struct CopiedDescription {
    std::vector<std::uint8_t> packet, metadata, code[7], meta[7];
    shader::GraphicsParts parts() const {
        shader::GraphicsParts p{packet, metadata, {}, {}};
        for (int s = 0; s < 7; ++s) p.code[s] = code[s], p.meta[s] = meta[s];
        return p;
    }
};

// A small worker pool for pipeline compiles (each compile runs DXC in a child process).
class CompilePool {
  public:
    void post(std::function<void()> job) {
        {
            std::lock_guard guard(lock_);
            jobs_.push_back(std::move(job));
            if (threads_.empty()) {
                const unsigned n = std::max(2u, std::thread::hardware_concurrency() / 2);
                for (unsigned i = 0; i < n; ++i) threads_.emplace_back([this] { run(); });
            }
        }
        ready_.notify_one();
    }

  private:
    void run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock guard(lock_);
                ready_.wait(guard, [this] { return !jobs_.empty(); });
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            job();
        }
    }
    std::mutex lock_;
    std::condition_variable ready_;
    std::deque<std::function<void()>> jobs_;
    std::vector<std::thread> threads_;
};
CompilePool& compile_pool() {
    static auto* pool = new CompilePool;  // never destroyed: workers outlive static destruction
    return *pool;
}

bool compile_graphics(ID3D12Device* device, const CopiedDescription& d, GraphicsTranslation& t, std::string& why) {
    const auto parts = d.parts();
    const auto path = cache_path(t.key);
    bool cached = false;
    if (path) {
        std::ifstream in(*path, std::ios::binary);
        std::uint32_t magic = 0, version = 0;
        in.read(reinterpret_cast<char*>(&magic), 4), in.read(reinterpret_cast<char*>(&version), 4);
        if (in && magic == 0x31504758 && version == kLoweringVersion) {
            const auto blob = [&](std::vector<std::uint8_t>& v) {
                std::uint32_t n = 0;
                in.read(reinterpret_cast<char*>(&n), 4);
                if (n > (64u << 20)) return false;
                v.resize(n);
                in.read(reinterpret_cast<char*>(v.data()), n);
                return static_cast<bool>(in);
            };
            cached = read_contract(in, t.vs_contract) && blob(t.vs) && read_contract(in, t.ps_contract) && blob(t.ps);
        }
    }
    shader::Program vs_program, ps_program;
    const bool has_ps = !parts.code[shader::kStagePs].empty();
    if (const char* error = shader::description_stage(parts, shader::kStageVs, vs_program)) return why = std::string("VS: ") + error, false;
    if (has_ps)
        if (const char* error = shader::description_stage(parts, shader::kStagePs, ps_program)) return why = std::string("PS: ") + error, false;
    if (!cached) {
        const auto lower = [&](const shader::Program& program, const shader::hlsl::GraphicsInfo& info, shader::hlsl::Output& out) -> bool {
            std::vector<std::uint32_t> words(program.code.size() / 4);
            std::memcpy(words.data(), program.code.data(), words.size() * 4);
            shader::ir::Program lifted;
            shader::ir::Error error;
            if (!shader::ir::lift(words, {.wave64 = program.wave_size == 64, .vgprs = program.vgprs}, lifted, error))
                return why = std::format("{} lift at {:#x}: {}", program.stage, error.offset, error.what), false;
            if (!shader::hlsl::lower_graphics(lifted, program, info, out))
                return why = std::format("{} lowering at {:#x}: {}", program.stage, out.error_offset, out.error), false;
            return true;
        };
        shader::hlsl::Output vs_out, ps_out;
        if (!lower(vs_program, {}, vs_out)) return false;
        if (has_ps && !lower(ps_program, {shader::description_ps_input_ena(parts), vs_out.contract.params}, ps_out)) return false;
        const auto vs = shader::dxc::compile_isolated(vs_out.source, L"main", L"vs_6_6");
        if (!vs.ok) return why = "VS DXC: " + vs.messages.substr(0, vs.messages.find('\n')), false;
        t.vs = vs.dxil, t.vs_contract = vs_out.contract;
        if (has_ps) {
            const auto ps = shader::dxc::compile_isolated(ps_out.source, L"main", L"ps_6_6");
            if (!ps.ok) return why = "PS DXC: " + ps.messages.substr(0, ps.messages.find('\n')), false;
            t.ps = ps.dxil, t.ps_contract = ps_out.contract;
        }
        if (path) {
            std::ofstream out(*path, std::ios::binary);
            const std::uint32_t head[2] = {0x31504758, kLoweringVersion};
            out.write(reinterpret_cast<const char*>(head), 8);
            const auto blob = [&](const std::vector<std::uint8_t>& v) {
                const auto n = static_cast<std::uint32_t>(v.size());
                out.write(reinterpret_cast<const char*>(&n), 4);
                out.write(reinterpret_cast<const char*>(v.data()), n);
            };
            write_contract(out, t.vs_contract), blob(t.vs), write_contract(out, t.ps_contract), blob(t.ps);
        }
    }
    t.vs_layout = vs_program.layout, t.ps_layout = ps_program.layout;
    t.vs_resources = vs_program.used;
    t.ps_resources = ps_program.used;
    for (const auto& u : vs_program.used)
        if (u.kind == 1 && u.root == 3) t.vs_samplers.push_back(u.slot);
    for (const auto& u : ps_program.used)
        if (u.kind == 1 && u.root == 3) t.ps_samplers.push_back(u.slot);
    decode_state(parts.packet, t);

    // Root signature: each stage's root constants at b0 (its own visibility),
    // and its immediate samplers at s0.. space1.
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    const auto stage = [&](const shader::hlsl::Interface& c, D3D12_SHADER_VISIBILITY visibility) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {0, 0, std::max<UINT>(c.root_constants, 4)};
        p.ShaderVisibility = visibility;
        params.push_back(p);
        for (std::size_t i = 0; i < c.immediate_samplers.size(); ++i)
            samplers.push_back(static_sampler_desc(c.immediate_samplers[i], i < c.immediate_compare.size() && c.immediate_compare[i],
                                                   static_cast<UINT>(i), visibility));
    };
    stage(t.vs_contract, D3D12_SHADER_VISIBILITY_VERTEX);
    if (has_ps) stage(t.ps_contract, D3D12_SHADER_VISIBILITY_PIXEL);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1 = {static_cast<UINT>(params.size()), params.data(), static_cast<UINT>(samplers.size()), samplers.data(),
                     D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &blob, &errors)))
        return why = std::string("root signature: ") + (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "serialize failed"), false;
    if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&t.root))))
        return why = "root signature creation failed", false;
    return true;
}

}  // namespace

std::shared_ptr<GraphicsTranslation> translate_graphics(Device& dev, const std::uint64_t* desc, std::string& why) {
    if (!is_readable_cpu_range(reinterpret_cast<std::uint64_t>(desc), 33 * 8)) return why = "unreadable description", nullptr;
    auto copied = std::make_shared<CopiedDescription>();
    const auto copy = [&](std::uint64_t at, std::uint64_t size, std::vector<std::uint8_t>& to) {
        if (!at || !size) return true;
        if (size > (16u << 20) || !is_readable_cpu_range(at, size)) return false;
        to.assign(reinterpret_cast<const std::uint8_t*>(at), reinterpret_cast<const std::uint8_t*>(at) + size);
        return true;
    };
    if (!copy(desc[1], desc[2], copied->packet) || !copy(desc[3], desc[4], copied->metadata)) return why = "unreadable packet", nullptr;
    for (int s = 0; s < 7; ++s)
        if (!copy(desc[5 + 4 * s], desc[6 + 4 * s], copied->code[s]) || !copy(desc[7 + 4 * s], desc[8 + 4 * s], copied->meta[s]))
            return why = "unreadable stage", nullptr;
    if (copied->code[shader::kStageVs].empty()) return why = "no vertex shader", nullptr;
    for (int s : {2, 3, 4, 5, 6})
        if (!copied->code[s].empty()) return why = "geometry, tessellation or fetch stages", nullptr;
    auto t = std::make_shared<GraphicsTranslation>();
    std::uint64_t key = fnv1a64(copied->packet, 0x6772617068696373ull ^ kLoweringVersion);
    for (int s = 0; s < 7; ++s) key = fnv1a64(copied->meta[s], fnv1a64(copied->code[s], key));
    t->key = key;
    ComPtr<ID3D12Device> device = dev.pc;
    compile_pool().post([copied, t, device] {
        std::string failure;
        if (compile_graphics(device.Get(), *copied, *t, failure)) {
            t->state = 1;
        } else {
            t->why = failure;
            t->state = -1;
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 16) eprintln("D3D12: graphics pipeline {:016x} not translated: {}", t->key, failure);
        }
    });
    return t;
}

bool bind_graphics(ID3D12GraphicsCommandList* list, GraphicsTranslation& t, const RootArguments& args,
                   const std::vector<D3D12_VERTEX_BUFFER_VIEW>& vertex_buffers, ID3D12DescriptorHeap* resources,
                   ID3D12DescriptorHeap* samplers, const DrawTargets& targets, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology,
                   const DrawArguments& draw, std::string& why) {
    std::shared_ptr<HeapInfo> res, smp;
    {
        std::lock_guard guard(g_lock);
        if (resources)
            if (const auto f = g_by_heap.find(resources); f != g_by_heap.end()) res = f->second;
        if (samplers)
            if (const auto f = g_by_heap.find(samplers); f != g_by_heap.end()) smp = f->second;
    }
    if (!res || !res->translated) return why = "no translated CBV/SRV/UAV heap is bound", false;
    ComPtr<ID3D12Device> device;
    list->GetDevice(IID_PPV_ARGS(&device));

    // A raw view of a native GPU address range in the heap's ring; its 16-byte descriptor.
    const auto buffer_descriptor = [&](std::optional<std::uint64_t> native, std::uint64_t bytes, std::uint32_t stride,
                                       std::uint32_t (&words)[4]) {
        const UINT slot = 2 * res->count + 1 + res->ring.fetch_add(1) % kRootBufferRing;
        const D3D12_CPU_DESCRIPTOR_HANDLE at{res->translated_cpu + std::size_t{slot} * res->translated_increment};
        const auto found = native ? resource_at(*native, 4, res->va_mappings) : std::nullopt;
        const std::uint64_t size = found ? std::min<std::uint64_t>(bytes, found->first->GetDesc().Width - found->second) : 0;
        const std::uint32_t slack = raw_view(device.Get(), found ? found->first : nullptr, found ? found->second : 0, size, false, at);
        words[0] = slot, words[1] = (stride & 0x3fff) << 16, words[2] = static_cast<std::uint32_t>(size), words[3] = slack;
    };
    // A 256-byte runtime table in descriptor memory; its 32-bit address.
    const auto table = [&](const std::vector<std::array<std::uint32_t, 4>>& entries) {
        const std::uint32_t index = res->tables.fetch_add(1) % kTables;
        const std::size_t offset = 32ull * res->count + std::size_t{kTableBytes} * index;
        for (std::size_t k = 0; k < entries.size() && k < kTableBytes / 16; ++k) std::memcpy(res->mapped + offset / 4 + 4 * k, entries[k].data(), 16);
        return kResourceWindow + static_cast<std::uint32_t>(offset);
    };
    const auto constants = [&](const shader::hlsl::Interface& c, const std::vector<shader::RootParam>& layout,
                               const std::vector<std::uint8_t>& sampler_tables,
                               const std::vector<shader::UsedResource>& used, bool vertex, std::vector<std::uint32_t>& out) -> bool {
        const std::uint32_t user = c.user_sgprs;
        out.assign(std::max<std::uint32_t>(c.root_constants, 4), 0);
        std::vector<std::array<std::uint32_t, 4>> views;  // root views by index (type 7)
        std::set<std::uint32_t> claimed;
        for (const auto& p : layout) {
            const std::uint32_t ud = p.user_data;
            for (std::uint32_t k = 0; k < std::max<std::uint32_t>(p.sgprs, 1); ++k) claimed.insert(ud + k);
            if (ud >= user) continue;
            switch (p.type) {
                case 0: {
                    const auto found = args.constants.find(p.slot);
                    for (std::uint32_t k = 0; k < p.sgprs && ud + k < user; ++k)
                        if (found != args.constants.end())
                            if (const auto v = found->second.find(k); v != found->second.end()) out[ud + k] = v->second;
                    break;
                }
                case 1: {
                    const auto found = args.views.find(p.slot);
                    if (found == args.views.end()) break;
                    out[ud] = static_cast<std::uint32_t>(found->second.xbox);
                    if (ud + 1 < user) out[ud + 1] = static_cast<std::uint32_t>(found->second.xbox >> 32);
                    break;
                }
                case 3: {
                    const auto found = args.tables.find(p.slot);
                    if (found == args.tables.end()) break;
                    const bool sampler = std::find(sampler_tables.begin(), sampler_tables.end(), p.slot) != sampler_tables.end();
                    const auto& heap = sampler ? smp : res;
                    const auto index = table_index(heap.get(), found->second);
                    if (!index)
                        return why = std::format("{} root table {} at {:#x} is outside the bound {} heap (resource {:#x}+{:#x}, sampler {:#x}+{:#x})",
                            vertex ? "VS" : "PS", p.slot, found->second, sampler ? "sampler" : "resource",
                            res ? res->gpu : 0, res ? std::uint64_t{res->count} * res->increment : 0,
                            smp ? smp->gpu : 0, smp ? std::uint64_t{smp->count} * smp->increment : 0), false;
                    static const bool trace_tables = config::get_bool("Debug", "TraceGraphicsTables", false);
                    static std::atomic<unsigned> traced{0};
                    const bool guest_table = !sampler && heap->xbox_cpu_base && heap->increment == 32;
                    const bool trace = trace_tables && guest_table && traced.fetch_add(1) < 16;
                    if (guest_table) {
                        for (const auto& range : used) {
                            if (range.root != 3 || range.slot != p.slot) continue;
                            const auto entry = std::uint64_t{*index} + range.table_offset / 8;
                            const auto kind = range.kind == 0 ? Record::Srv :
                                range.kind == 2 ? Record::Cbv : range.kind == 3 ? Record::Uav : Record::None;
                            const bool aligned = kind != Record::None && (range.dwords == 4 || range.dwords == 8) &&
                                (range.table_offset % 8) == 0 && entry < heap->count;
                            const bool mapped = aligned &&
                                (refresh_copied_view(*heap, static_cast<UINT>(entry), kind) ||
                                 (range.dwords == 4 && kind != Record::Uav &&
                                  refresh_inline_buffer(device.Get(), *heap, static_cast<UINT>(entry))));
                            if (trace)
                                eprintln("D3D12: {} {:#x} table {} range kind {} at dword {} ({} dwords, translated inline: {})",
                                    vertex ? "VS" : "PS", t.key, p.slot, range.kind, range.table_offset, range.dwords, mapped);
                        }
                    }
                    if (trace) {
                        std::lock_guard guard(heap->inline_lock);
                        const auto address = heap->xbox_cpu_base + (std::uint64_t{*index} * heap->increment);
                        for (UINT n = 0; n < std::min<UINT>(8, heap->count - *index); ++n) {
                            std::uint32_t raw[8]{};
                            const auto at = address + std::uint64_t{n} * heap->increment;
                            if (is_readable_cpu_range(at, sizeof raw)) std::memcpy(raw, reinterpret_cast<const void*>(at), sizeof raw);
                            const auto* shadow = heap->mapped + 8ull * (*index + n);
                            eprintln("D3D12: {} {:#x} table {}+{} guest {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}; host {:08x} {:08x} {:08x} {:08x}",
                                vertex ? "VS" : "PS", t.key, p.slot, n, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
                                shadow[0], shadow[1], shadow[2], shadow[3]);
                        }
                    }
                    out[ud] = sampler ? kSamplerWindow + 16 * *index : kResourceWindow + 32 * *index;
                    break;
                }
                case 5: out[ud] = kResourceWindow; break;
                case 6: out[ud] = kSamplerWindow; break;
                case 7: {
                    const auto found = args.views.find(p.slot);
                    std::array<std::uint32_t, 4> words{};
                    std::uint32_t w[4] = {};
                    buffer_descriptor(found != args.views.end() ? found->second.native : std::nullopt, 0x10000, 4, w);
                    std::memcpy(words.data(), w, 16);
                    out[ud] = static_cast<std::uint32_t>(views.size());
                    views.push_back(words);
                    break;
                }
                default: break;
            }
        }
        for (const std::uint32_t ud : c.runtime_tables) {
            if (ud >= user) continue;
            if (vertex && ud == 0) {
                std::vector<std::array<std::uint32_t, 4>> entries;
                for (const auto& vb : vertex_buffers) {
                    std::uint32_t w[4] = {};
                    buffer_descriptor(vb.BufferLocation ? std::optional<std::uint64_t>(vb.BufferLocation) : std::nullopt, vb.SizeInBytes,
                                      vb.StrideInBytes, w);
                    entries.push_back({w[0], w[1], w[2], w[3]});
                }
                out[ud] = table(entries);
                if (ud + 1 < user) out[ud + 1] = 0;
                claimed.insert(ud), claimed.insert(ud + 1);
            } else {
                out[ud] = table(views);
                claimed.insert(ud);
            }
        }
        // The vertex shader's base vertex and start instance (s2, s3) when free.
        if (vertex) {
            if (user > 2 && !claimed.count(2)) out[2] = draw.indexed ? static_cast<std::uint32_t>(draw.base_vertex) : 0;
            if (user > 3 && !claimed.count(3)) out[3] = draw.start_instance;
        }
        out[user] = 2 * res->count;
        out[user + 1] = kResourceWindow;
        out[user + 2] = kSamplerWindow;
        return true;
    };
    std::vector<std::uint32_t> vs_constants, ps_constants;
    if (!constants(t.vs_contract, t.vs_layout, t.vs_samplers, t.vs_resources, true, vs_constants)) return false;
    if (!t.ps.empty() && !constants(t.ps_contract, t.ps_layout, t.ps_samplers, t.ps_resources, false, ps_constants)) return false;

    // The PC pipeline for these targets and topology.
    std::string key = std::format("{}:{}:{}:{}:{}", static_cast<int>(topology), targets.count,
        static_cast<int>(targets.depth), targets.samples, draw.rectangle_list);
    for (UINT i = 0; i < targets.count; ++i) key += std::format(":{}", static_cast<int>(targets.colors[i]));
    ComPtr<ID3D12PipelineState> pso;
    {
        std::lock_guard guard(t.lock);
        if (const auto found = t.variants.find(key); found != t.variants.end()) pso = found->second;
    }
    if (!pso) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = t.root.Get();
        d.VS = {t.vs.data(), t.vs.size()};
        if (!t.ps.empty()) d.PS = {t.ps.data(), t.ps.size()};
        if (draw.rectangle_list) {
            const auto shader = rectangle_geometry(t.vs_contract.params, why);
            if (!shader) return false;
            d.GS = *shader;
        }
        d.BlendState = t.blend;
        d.SampleMask = UINT_MAX;
        d.RasterizerState = t.raster;
        d.DepthStencilState = t.depth;
        if (targets.depth == DXGI_FORMAT_UNKNOWN) d.DepthStencilState.DepthEnable = FALSE, d.DepthStencilState.StencilEnable = FALSE;
        d.PrimitiveTopologyType = topology;
        d.NumRenderTargets = targets.count;
        for (UINT i = 0; i < targets.count; ++i) d.RTVFormats[i] = targets.colors[i];
        d.DSVFormat = targets.depth;
        d.SampleDesc = {std::max<UINT>(targets.samples, 1), 0};
        static const bool trace = config::get_bool("Debug", "TraceGraphicsTables", false);
        if (trace && draw.rectangle_list)
            eprintln("D3D12: rectangle pipeline {:016x} RT0 format {} write mask {:#x} blend {} src {} dst {} depth {} pixel target mask {:#x}",
                t.key, static_cast<unsigned>(d.RTVFormats[0]), d.BlendState.RenderTarget[0].RenderTargetWriteMask,
                d.BlendState.RenderTarget[0].BlendEnable, static_cast<unsigned>(d.BlendState.RenderTarget[0].SrcBlend),
                static_cast<unsigned>(d.BlendState.RenderTarget[0].DestBlend), d.DepthStencilState.DepthEnable, t.ps_contract.targets);
        if (const HRESULT hr = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)); FAILED(hr))
            return why = std::format("PC pipeline creation failed ({:#010x}, topology {}, {} color targets, depth {}, {} samples)",
                static_cast<std::uint32_t>(hr), static_cast<int>(topology), targets.count, static_cast<int>(targets.depth), targets.samples), false;
        std::lock_guard guard(t.lock);
        t.variants[key] = pso;
    }
    ID3D12DescriptorHeap* heaps[2] = {res->translated.Get(), samplers};
    list->SetDescriptorHeaps(samplers ? 2 : 1, heaps);
    list->SetGraphicsRootSignature(t.root.Get());
    list->SetGraphicsRoot32BitConstants(0, static_cast<UINT>(vs_constants.size()), vs_constants.data(), 0);
    if (!t.ps.empty()) list->SetGraphicsRoot32BitConstants(1, static_cast<UINT>(ps_constants.size()), ps_constants.data(), 0);
    list->SetPipelineState(pso.Get());
    return true;
}

}  // namespace xc::d3d12x
