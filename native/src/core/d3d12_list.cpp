// Command allocators, command lists and queue submission on the Xbox device.
// Port of the allocator/list sections of src/d3d12x.rs.
//
// A wrapped list records into native lists created on first use. A memory
// wait (slot 74) splits the recording into segments; each segment's native
// list is closed and a continuation reapplies the bound state. Queue
// execution submits segments in order, waits on each segment's memory
// condition, and publishes CPU markers after the GPU completes them.
#include "core/crash.h"
#include "core/config.h"
#include "core/d3d12_device.h"
#include "core/d3d12_translate.h"
#include "core/text.h"
#include "core/traps.h"

#include <algorithm>
#include <array>
#include <set>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>
#include <span>
#include <map>
#include <variant>

namespace xc::d3d12x {

namespace {

constexpr std::size_t kAllocatorSlots = 16;
// GTA VI calls list slots up to +0x428 (slot 133) and beyond PC numbering.
constexpr std::size_t kListSlots = 256;

// Stops the run without running exit handlers: the game shares the CRT and
// its atexit handlers would run more title code (see traps::terminate).
[[noreturn]] void fatal() { traps::terminate(); }

// ---- Allocators ---------------------------------------------------------------

struct CommandAllocator {
    ComPtr<ID3D12CommandAllocator> pc;
    D3D12_COMMAND_LIST_TYPE kind;
    // PC D3D12 owns command memory and does not request Xbox allocation packets.
    std::mutex provider_lock;
    std::optional<std::pair<std::uintptr_t, std::uintptr_t>> memory_provider;
};

HRESULT __stdcall allocator_reset(void* self) { return com::Object<CommandAllocator>::get(self).value.pc->Reset(); }

// Slot 9 registers a command-memory provider and its context. At
// 0x1401884fe the callback is 0x14555df10, which allocates an aligned block
// and records it in the context. The PC allocator owns its command memory.
void __stdcall allocator_set_memory_provider(void* self, const void* provider, void* context) {
    auto& allocator = com::Object<CommandAllocator>::get(self).value;
    std::lock_guard guard(allocator.provider_lock);
    if (provider)
        allocator.memory_provider = std::pair{reinterpret_cast<std::uintptr_t>(provider),
                                              reinterpret_cast<std::uintptr_t>(context)};
    else
        allocator.memory_provider.reset();
}

// Allocator slot 8 is Reset in PC numbering.
const std::uintptr_t* allocator_vtable() {
    static const std::uintptr_t* table = com::vtable<CommandAllocator>(
        "ID3D12CommandAllocatorX", kAllocatorSlots,
        {{8, com::fn(&allocator_reset)}, {9, com::fn(&allocator_set_memory_provider)}});
    return table;
}

// Device slot 9, CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE, REFIID, void**).
HRESULT __stdcall create_command_allocator(void* self, std::int32_t kind, const void* iid, void** out) {
    if (!out) return E_POINTER;
    const auto type = static_cast<D3D12_COMMAND_LIST_TYPE>(kind);
    ComPtr<ID3D12CommandAllocator> allocator;
    if (const HRESULT hr = device(self).pc->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)); FAILED(hr))
        return hr;
    auto* object =
        new com::Object<CommandAllocator>{allocator_vtable(), 1, com::read_iid(iid), "ID3D12CommandAllocatorX", {}};
    object->value.pc = std::move(allocator);
    object->value.kind = type;
    *out = object;
    return S_OK;
}

// ---- Recording state ------------------------------------------------------------

// The native list and allocator of one segment, created on first command.
struct SegmentBackend {
    ComPtr<ID3D12Device> device;
    UINT node_mask;
    D3D12_COMMAND_LIST_TYPE kind;
    ComPtr<ID3D12PipelineState> pso;
    std::once_flag once;
    HRESULT result = S_OK;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandAllocator> allocator;
    std::atomic<bool> started{false};

    // Each recording has its own allocator; the list wrapper retains both
    // until every native list of the recording completes.
    HRESULT start() {
        std::call_once(once, [&] {
            if (started.load()) return;  // adopted continuation
            result = device->CreateCommandAllocator(kind, IID_PPV_ARGS(&allocator));
            if (SUCCEEDED(result))
                result = device->CreateCommandList(node_mask, kind, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list));
            started.store(true);
        });
        return result;
    }
    // A continuation that already has its native list (after a split).
    void adopt(ComPtr<ID3D12GraphicsCommandList> next, ComPtr<ID3D12CommandAllocator> owner) {
        std::call_once(once, [&] {
            list = std::move(next);
            allocator = std::move(owner);
            started.store(true);
        });
    }
};

std::shared_ptr<SegmentBackend> deferred(ID3D12Device* device, UINT node, D3D12_COMMAND_LIST_TYPE kind,
                                         ID3D12PipelineState* pso) {
    auto backend = std::make_shared<SegmentBackend>();
    backend->device = device;
    backend->node_mask = node;
    backend->kind = kind;
    backend->pso = pso;
    return backend;
}

bool is_writable_marker(std::uintptr_t address, std::size_t size) {
    if (address == 0 || address % size != 0) return false;
    MEMORY_BASIC_INFORMATION region{};
    return VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof region) != 0 && region.State == MEM_COMMIT &&
           region.Protect == PAGE_READWRITE &&
           address + size <= reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
}

// A CPU-visible write the title expects once the GPU passes it.
struct Value32Marker {
    std::uintptr_t address;
    std::uint32_t value;
};
struct TimestampMarker {
    std::uintptr_t address;
    ComPtr<ID3D12QueryHeap> query;
    ComPtr<ID3D12Resource> readback;
};
struct DrawProbe {
    std::uint64_t pipeline;
    ComPtr<ID3D12QueryHeap> query;
    ComPtr<ID3D12Resource> readback;
};
using CpuMarker = std::variant<Value32Marker, TimestampMarker, DrawProbe>;

bool publish(const CpuMarker& marker, std::string& error) {
    if (const auto* value = std::get_if<Value32Marker>(&marker)) {
        if (!is_writable_marker(value->address, 4)) return error = "CPU marker destination is no longer writable", false;
        std::atomic_ref(*reinterpret_cast<std::uint32_t*>(value->address)).store(value->value, std::memory_order_release);
        return true;
    }
    if (const auto* probe = std::get_if<DrawProbe>(&marker)) {
        void* mapped = nullptr;
        const D3D12_RANGE read{0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)};
        if (SUCCEEDED(probe->readback->Map(0, &read, &mapped)) && mapped) {
            D3D12_QUERY_DATA_PIPELINE_STATISTICS stats{};
            std::memcpy(&stats, mapped, sizeof stats);
            const D3D12_RANGE written{0, 0};
            probe->readback->Unmap(0, &written);
            eprintln("D3D12: draw {:016x} IA vertices {} / primitives {}, VS {}, GS {} / primitives {}, clipped {}/{}, PS {}",
                probe->pipeline, stats.IAVertices, stats.IAPrimitives, stats.VSInvocations, stats.GSInvocations, stats.GSPrimitives,
                stats.CPrimitives, stats.CInvocations, stats.PSInvocations);
        }
        return true;
    }
    const auto& stamp = std::get<TimestampMarker>(marker);
    if (!is_writable_marker(stamp.address, 8)) return error = "CPU marker destination is no longer writable", false;
    void* mapped = nullptr;
    const D3D12_RANGE read{0, 8};
    if (FAILED(stamp.readback->Map(0, &read, &mapped)) || !mapped) return error = "timestamp readback map failed", false;
    std::uint64_t timestamp;
    std::memcpy(&timestamp, mapped, 8);
    const D3D12_RANGE written{0, 0};
    stamp.readback->Unmap(0, &written);
    std::atomic_ref(*reinterpret_cast<std::uint64_t*>(stamp.address)).store(timestamp, std::memory_order_release);
    return true;
}

// A GPU-side wait on a title value: proceed once *address >= reference.
struct ValueWait {
    std::uintptr_t address;
    std::uint64_t reference;

    bool until_ready(std::string& error) const {
        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            if (!is_writable_marker(address, 8)) return error = "unavailable wait address", false;
            const std::uint64_t value =
                std::atomic_ref(*reinterpret_cast<std::uint64_t*>(address)).load(std::memory_order_acquire);
            if (value >= reference) return true;
            if (std::chrono::steady_clock::now() - start >= std::chrono::seconds(5)) {
                error = std::format("{:#x}: {:#x} is below {:#x}", address, value, reference);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

struct ListSegment {
    std::shared_ptr<SegmentBackend> backend;
    std::vector<CpuMarker> markers;
    std::optional<ValueWait> wait;

    ID3D12GraphicsCommandList* pc() const {
        if (const HRESULT hr = backend->start(); FAILED(hr)) {
            eprintln("D3D12: could not begin native command recording: 0x{:08x}", static_cast<std::uint32_t>(hr));
            traps::terminate();
        }
        return backend->list.Get();
    }
};

struct RenderTargets {
    ComPtr<ID3D12DescriptorHeap> colors, depth;
    UINT color_count = 0;
    bool depth_bound = false;

    // Bound descriptors were copied into the owned CPU heaps.
    void apply(ID3D12GraphicsCommandList* list) const {
        D3D12_CPU_DESCRIPTOR_HANDLE color{}, depth_handle{};
        if (color_count) color = colors->GetCPUDescriptorHandleForHeapStart();
        if (depth_bound) depth_handle = depth->GetCPUDescriptorHandleForHeapStart();
        list->OMSetRenderTargets(color_count, color_count ? &color : nullptr, TRUE, depth_bound ? &depth_handle : nullptr);
    }
};

struct ShadingRate {
    D3D12_SHADING_RATE rate;
    D3D12_SHADING_RATE_COMBINER combiners[2];
    bool operator==(const ShadingRate& other) const {
        return rate == other.rate && combiners[0] == other.combiners[0] && combiners[1] == other.combiners[1];
    }
};
constexpr ShadingRate kFullRate = {D3D12_SHADING_RATE_1X1,
                                   {D3D12_SHADING_RATE_COMBINER_PASSTHROUGH, D3D12_SHADING_RATE_COMBINER_PASSTHROUGH}};

bool shading_rate_supported(const ShadingRate& requested, ID3D12Device* device) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 options{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options, sizeof options)) ||
        options.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED)
        return false;
    bool valid_rate;
    switch (requested.rate) {
        case 0: case 1: case 4: case 5: valid_rate = true; break;
        case 6: case 9: case 10: valid_rate = options.AdditionalShadingRatesSupported; break;
        default: valid_rate = false;
    }
    if (!valid_rate) return false;
    for (auto combiner : requested.combiners)
        if (combiner < 0 || combiner > 4) return false;
    if (requested.combiners[0] == kFullRate.combiners[0] && requested.combiners[1] == kFullRate.combiners[1]) return true;
    if (options.VariableShadingRateTier < D3D12_VARIABLE_SHADING_RATE_TIER_2) return false;
    if (requested.combiners[0] != 4 && requested.combiners[1] != 4) return true;
    D3D12_FEATURE_DATA_D3D12_OPTIONS10 options10{};
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS10, &options10, sizeof options10)) &&
           options10.VariableRateShadingSumCombinerSupported;
}

bool apply_shading_rate(const ShadingRate& rate, ID3D12GraphicsCommandList* list) {
    ComPtr<ID3D12GraphicsCommandList5> list5;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(&list5)))) return false;
    list5->RSSetShadingRate(rate.rate, rate.combiners);
    return true;
}

// Depth-bounds range recorded by slot 70.
struct DepthBounds {
    float min, max;
    bool operator==(const DepthBounds&) const = default;
};
// PC D3D12 default and the title's fallback pair at 0x146159bc0.
constexpr DepthBounds kDefaultBounds = {0.0f, 1.0f};

// Forwards through ID3D12GraphicsCommandList1 when the adapter reports
// DepthBoundsTestSupported. Without it no native pipeline can enable the
// test, so the range has no effect.
void apply_depth_bounds(const DepthBounds& bounds, ID3D12GraphicsCommandList* list) {
    static std::once_flag once;
    static bool supported = false;
    std::call_once(once, [&] {
        ComPtr<ID3D12Device> device;
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 options{};
        supported = SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) &&
                    SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &options, sizeof options)) &&
                    options.DepthBoundsTestSupported;
        if (!supported) eprintln("D3D12: adapter lacks depth-bounds testing; slot 70 ranges are recorded only");
    });
    if (!supported) return;
    ComPtr<ID3D12GraphicsCommandList1> list1;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(&list1)))) {
        eprintln("D3D12: depth bounds need ID3D12GraphicsCommandList1");
        return;
    }
    list1->OMSetDepthBounds(bounds.min, bounds.max);
}

enum class RootViewKind { ConstantBuffer, ShaderResource, UnorderedAccess };
const char* kind_name(RootViewKind kind) {
    switch (kind) {
        case RootViewKind::ConstantBuffer: return "ConstantBuffer";
        case RootViewKind::ShaderResource: return "ShaderResource";
        default: return "UnorderedAccess";
    }
}
D3D12_ROOT_PARAMETER_TYPE parameter_type(RootViewKind kind) {
    switch (kind) {
        case RootViewKind::ConstantBuffer: return D3D12_ROOT_PARAMETER_TYPE_CBV;
        case RootViewKind::ShaderResource: return D3D12_ROOT_PARAMETER_TYPE_SRV;
        default: return D3D12_ROOT_PARAMETER_TYPE_UAV;
    }
}

// A root SRV or UAV translated to a native GPU address; absent when no
// registered range covers the title's address. A null address is forwarded
// as null, which D3D12 accepts for unreferenced root views.
struct RootView {
    RootViewKind kind;
    UINT index;
    std::optional<std::uint64_t> native;
    bool compute = false;
    std::uint64_t xbox = 0;  // the title's address (translated shaders read it as user data)

    void apply(ID3D12GraphicsCommandList* list) const {
        if (!native) return;
        switch (kind) {
            case RootViewKind::ConstantBuffer:
                compute ? list->SetComputeRootConstantBufferView(index, *native)
                        : list->SetGraphicsRootConstantBufferView(index, *native);
                break;
            case RootViewKind::ShaderResource:
                compute ? list->SetComputeRootShaderResourceView(index, *native)
                        : list->SetGraphicsRootShaderResourceView(index, *native);
                break;
            case RootViewKind::UnorderedAccess:
                compute ? list->SetComputeRootUnorderedAccessView(index, *native)
                        : list->SetGraphicsRootUnorderedAccessView(index, *native);
                break;
        }
    }
};

// A descriptor table bound at one root index, replayed after a split.
struct RootTable {
    bool compute;
    UINT index;
    std::uint64_t handle;
    void apply(ID3D12GraphicsCommandList* list) const {
        compute ? list->SetComputeRootDescriptorTable(index, {handle})
                : list->SetGraphicsRootDescriptorTable(index, {handle});
    }
};

// 32-bit root constants at one root index (dword offset -> value).
struct RootConstants {
    bool compute;
    UINT index;
    std::map<UINT, UINT> values;
    void apply(ID3D12GraphicsCommandList* list) const {
        for (const auto& [offset, value] : values)
            compute ? list->SetComputeRoot32BitConstant(index, value, offset)
                    : list->SetGraphicsRoot32BitConstant(index, value, offset);
    }
};

struct ListRecording {
    ListSegment active;
    std::vector<ListSegment> previous;
    bool closed = false;
    ComPtr<ID3D12PipelineState> initial_pso;
    std::vector<ComPtr<ID3D12PipelineState>> pipeline_history;
    std::vector<ComPtr<ID3D12DescriptorHeap>> heaps;
    std::optional<D3D_PRIMITIVE_TOPOLOGY> topology;
    std::vector<D3D12_VIEWPORT> viewports;
    std::vector<RECT> scissors;
    std::optional<D3D12_INDEX_BUFFER_VIEW> index_view;
    RenderTargets render_targets;
    ComPtr<ID3D12RootSignature> graphics_root, compute_root;
    // The bound compute pipeline's translation. Compute root state is only
    // recorded; each Dispatch binds it (translated or not).
    std::shared_ptr<const Translation> compute_translation;
    // The bound console graphics pipeline, and the formats of the bound
    // targets its PC pipeline is made for at each draw.
    std::shared_ptr<GraphicsTranslation> graphics_translation;
    DrawTargets targets;
    std::uintptr_t primary_target = 0;
    std::uint64_t skipped_draws = 0;
    std::vector<RootView> root_views;
    std::vector<RootTable> root_tables;
    std::vector<RootConstants> root_constants;
    std::vector<D3D12_VERTEX_BUFFER_VIEW> vertex_views;
    UINT vertex_start = 0;
    bool vertex_unmapped = false;
    bool force_pixel_depth_order = false;
    std::optional<std::array<float, 4>> blend_factor;
    UINT stencil_ref = 0;
    std::optional<DepthBounds> depth_bounds;
    std::uint64_t quad_sample_mask = UINT64_MAX;
    std::optional<ShadingRate> shading_rate;

    ListRecording(std::shared_ptr<SegmentBackend> backend, ID3D12PipelineState* pso)
        : active{std::move(backend), {}, std::nullopt}, initial_pso(pso) {}

    ID3D12GraphicsCommandList* draw_list(const char* call, std::optional<std::pair<UINT, UINT>> index_range,
                                         bool compute_call = false) const {
        const char* reason = nullptr;
        if (!compute_call && force_pixel_depth_order) {
            reason = "Xbox pixel shader depth ordering requires a translated pipeline";
        } else if (!compute_call && quad_sample_mask != UINT64_MAX) {
            reason = "an Xbox quad sample mask requires a translated pipeline";
        } else if (std::any_of(root_views.begin(), root_views.end(),
                               [&](const RootView& v) { return !v.native && v.compute == compute_call; })) {
            reason = "a root shader view has no mapped GPU address";
        } else if (!compute_call && vertex_unmapped) {
            reason = "a vertex buffer has no mapped GPU address";
        } else if (!initial_pso) {
            reason = "no compatible pipeline state is bound";
        } else if (index_range) {
            bool fits = false;
            if (index_view) {
                const UINT stride = index_view->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
                fits = std::uint64_t{index_range->first} + index_range->second <= index_view->SizeInBytes / stride;
            }
            if (!fits) reason = "indices are outside a bound PC index buffer";
        }
        if (reason) {
            std::string from;
            for (const auto& caller : crash::callers(0, 3)) from += (from.empty() ? "" : " <- ") + caller;
            eprintln("D3D12: {} blocked: {} (from {})", call, reason, from);
            traps::terminate();
        }
        return active.pc();
    }
};

bool bind_draw(ListRecording& recording, ID3D12GraphicsCommandList* native, const char* call, const DrawArguments& draw);
void restore_heaps(ListRecording& recording, ID3D12GraphicsCommandList* native);

struct CommandList {
    std::mutex lock;
    std::unique_ptr<ListRecording> recording;
    UINT node_mask;
    std::shared_ptr<VaMappings> va_mappings;
    // The last calls made on the list, printed when Close fails (no debug
    // layer is needed to see what preceded an invalid command).
    std::array<const char*, 48> trail{};
    std::atomic<unsigned> trail_at{0};
};

// Fields the title reads and writes inline on its list objects. It compares
// the cursor at +0x18 with limits including +0x30 (0x14003258a); zero cursor
// and limits route every call through the vtable. The title still writes
// inline state at +0x544..+0x564, which lands in `inline_state`.
struct XboxListFields {
    std::uint64_t preamble[2];
    std::uint64_t cursor;
    std::uint64_t limits[4];
    std::uint64_t inline_state[(0x600 - 0x40) / 8];
};

// The list's COM layout: vtable, the Xbox-facing fields, then host state.
struct ListObject {
    const std::uintptr_t* vtable;
    XboxListFields fields;
    std::atomic<std::uint32_t> refs;
    std::optional<com::Iid> iid;
    CommandList value;
};
static_assert(offsetof(ListObject, fields) + offsetof(XboxListFields, cursor) == 0x18);
static_assert(offsetof(ListObject, fields) + offsetof(XboxListFields, limits) == 0x20);
static_assert(offsetof(ListObject, fields) + sizeof(XboxListFields) == 0x600);

CommandList& list_of(void* self) { return static_cast<ListObject*>(self)->value; }
CommandList& traced(void* self, const char* call) {
    CommandList& list = list_of(self);
    list.trail[list.trail_at.fetch_add(1, std::memory_order_relaxed) % list.trail.size()] = call;
    return list;
}
std::string trail_of(const CommandList& list) {
    std::string text;
    const unsigned end = list.trail_at.load(std::memory_order_relaxed);
    for (unsigned i = end > list.trail.size() ? end - static_cast<unsigned>(list.trail.size()) : 0; i < end; ++i)
        if (const char* call = list.trail[i % list.trail.size()]) text += std::string(text.empty() ? "" : ", ") + call;
    return text;
}

std::uint32_t __stdcall list_add_ref(void* self) {
    return static_cast<ListObject*>(self)->refs.fetch_add(1, std::memory_order_acq_rel) + 1;
}
std::uint32_t __stdcall list_release(void* self) {
    const std::uint32_t left = static_cast<ListObject*>(self)->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (left == 0) delete static_cast<ListObject*>(self);
    return left;
}
std::int32_t __stdcall list_query_interface(void* self, const void* iid, void** out) {
    if (!out) return E_POINTER;
    static constexpr com::Iid kUnknown = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    const auto* object = static_cast<ListObject*>(self);
    const auto requested = com::read_iid(iid);
    if (object->iid && requested && *requested != *object->iid && *requested != kUnknown) {
        com::log_refused("ID3D12GraphicsCommandListX", *requested);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    list_add_ref(self);
    *out = self;
    return S_OK;
}

const std::uintptr_t* list_vtable();

void* make_list(CommandList&& list, std::optional<com::Iid> iid) {
    auto* object = new ListObject{list_vtable(), {}, 1, iid, {}};
    object->value.recording = std::move(list.recording);
    object->value.node_mask = list.node_mask;
    object->value.va_mappings = std::move(list.va_mappings);
    return object;
}

// ---- List slots -------------------------------------------------------------------

// Slot 25 binds a pipeline created by the compatibility device.
void __stdcall list_set_pipeline_state(void* self, void* pipeline) {
    ID3D12PipelineState* native = native_pipeline(pipeline);
    if (auto graphics = pipeline_graphics(pipeline)) {
        // A console graphics pipeline: its PC pipeline is set at each draw.
        auto& list = traced(self, __func__);
        std::lock_guard guard(list.lock);
        list.recording->graphics_translation = std::move(graphics);
        list.recording->compute_translation = nullptr;
        return;
    }
    if (!native) {
        eprintln("D3D12: SetPipelineState requires a compatible pipeline");
        traps::terminate();
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    recording.active.pc()->SetPipelineState(native);
    recording.compute_translation = pipeline_translation(pipeline);
    recording.graphics_translation = nullptr;
    const bool known = std::any_of(recording.pipeline_history.begin(), recording.pipeline_history.end(),
                                   [&](const auto& p) { return p.Get() == native; });
    if (!known) recording.pipeline_history.emplace_back(native);
    recording.initial_pso = native;
}

std::optional<DrawProbe> begin_draw_probe(ID3D12GraphicsCommandList* list, std::uint64_t pipeline) {
    static const bool trace = config::get_bool("Debug", "TraceGraphicsTables", false);
    static std::atomic<unsigned> traced{0};
    if (!trace || traced.fetch_add(1) >= 8) return std::nullopt;
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return std::nullopt;
    DrawProbe probe{pipeline};
    const D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
                                    1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    if (FAILED(device->CreateQueryHeap(&query, IID_PPV_ARGS(&probe.query))) ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&probe.readback)))) return std::nullopt;
    list->BeginQuery(probe.query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
    return probe;
}

void end_draw_probe(ListSegment& segment, std::optional<DrawProbe> probe) {
    if (!probe) return;
    auto* list = segment.pc();
    list->EndQuery(probe->query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
    list->ResolveQueryData(probe->query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, probe->readback.Get(), 0);
    segment.markers.emplace_back(std::move(*probe));
}

// Slot 12: DrawInstanced(vertices, instances, firstVertex, firstInstance).
void __stdcall list_draw_instanced(void* self, UINT vertices, UINT instances, UINT first_vertex, UINT first_instance) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    if (recording.graphics_translation) {
        ID3D12GraphicsCommandList* native = recording.active.pc();
        if (!bind_draw(recording, native, "DrawInstanced", {false, 0, first_instance})) return;
        auto probe = begin_draw_probe(native, recording.graphics_translation->key);
        native->DrawInstanced(vertices, instances, first_vertex, first_instance);
        end_draw_probe(recording.active, std::move(probe));
        restore_heaps(recording, native);
        return;
    }
    recording.draw_list("DrawInstanced", std::nullopt)->DrawInstanced(vertices, instances, first_vertex, first_instance);
}

// Slot 13: DrawIndexedInstanced, including the signed base vertex.
void __stdcall list_draw_indexed_instanced(void* self, UINT indices, UINT instances, UINT first_index, INT base_vertex,
                                           UINT first_instance) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    if (recording.graphics_translation) {
        ID3D12GraphicsCommandList* native = recording.active.pc();
        if (!bind_draw(recording, native, "DrawIndexedInstanced", {true, base_vertex, first_instance})) return;
        auto probe = begin_draw_probe(native, recording.graphics_translation->key);
        native->DrawIndexedInstanced(indices, instances, first_index, base_vertex, first_instance);
        end_draw_probe(recording.active, std::move(probe));
        restore_heaps(recording, native);
        return;
    }
    recording.draw_list("DrawIndexedInstanced", std::pair{first_index, indices})
        ->DrawIndexedInstanced(indices, instances, first_index, base_vertex, first_instance);
}

// Slot 20: IASetPrimitiveTopology. At 0x1400325ba the caller passes the
// primitive type in EDX. A translated RECTLIST draw expands each triangle
// through its geometry shader.
constexpr auto kXboxRectangleList = static_cast<D3D_PRIMITIVE_TOPOLOGY>(17);
D3D_PRIMITIVE_TOPOLOGY native_topology(D3D_PRIMITIVE_TOPOLOGY value) {
    return value == kXboxRectangleList ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST : value;
}

void __stdcall list_set_primitive_topology(void* self, std::int32_t topology) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    const auto value = static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology);
    list.recording->active.pc()->IASetPrimitiveTopology(native_topology(value));
    list.recording->topology = value;
}

template <class T>
std::span<const T> rasterizer_array(UINT count, const T* values) {
    if (count == 0) return {};
    if (count > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE || !values) {
        eprintln("D3D12: invalid rasterizer array (count {})", count);
        traps::terminate();
    }
    return {values, count};
}

// Slot 21 forwards the viewport array with the PC layout.
void __stdcall list_set_viewports(void* self, UINT count, const D3D12_VIEWPORT* values) {
    const auto viewports = rasterizer_array(count, values);
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->RSSetViewports(count, viewports.data());
    list.recording->viewports.assign(viewports.begin(), viewports.end());
}

// Slot 22 forwards the scissor array with the PC layout.
void __stdcall list_set_scissors(void* self, UINT count, const RECT* values) {
    const auto scissors = rasterizer_array(count, values);
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->RSSetScissorRects(count, scissors.data());
    list.recording->scissors.assign(scissors.begin(), scissors.end());
}

// Slot 23 passes four floats at 0x140032a06. A null array restores the default.
void __stdcall list_set_blend_factor(void* self, const float* factor) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->OMSetBlendFactor(factor);
    if (factor) list.recording->blend_factor = std::array{factor[0], factor[1], factor[2], factor[3]};
    else list.recording->blend_factor.reset();
}

// Slot 24 forwards the stencil reference passed in EDX at 0x14003299b.
void __stdcall list_set_stencil_ref(void* self, UINT reference) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->OMSetStencilRef(reference);
    list.recording->stencil_ref = reference;
}

// Slot 70: OMSetDepthBounds-shaped (min, max). At 0x140033390 the title
// loads a float pair from [list state+0x12370], or (0.0, 1.0) from
// 0x146159bc0, into XMM1 and its high lane into XMM2, then calls +0x230. It
// caches the pair at +0x123f0 and skips the call when unchanged.
void __stdcall list_set_depth_bounds(void* self, float min, float max) {
    const DepthBounds bounds{min, max};
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    if (recording.depth_bounds.value_or(kDefaultBounds) == bounds) return;
    apply_depth_bounds(bounds, recording.active.pc());
    if (bounds == kDefaultBounds) recording.depth_bounds.reset();
    else recording.depth_bounds = bounds;
}

// Slot 142 receives a quad-wide sample mask in RDX at 0x1400329e3. Only the
// default unmasked state works with a native PC pipeline so far.
void __stdcall list_set_quad_sample_mask(void* self, std::uint64_t mask) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->quad_sample_mask = mask;
    if (mask != UINT64_MAX) {
        static std::once_flag reported;
        std::call_once(reported, [&] { eprintln("D3D12: recorded Xbox quad sample mask {:#018x}", mask); });
    }
}

void forget_root_arguments(ListRecording& recording, bool compute) {
    std::erase_if(recording.root_views, [&](const RootView& v) { return v.compute == compute; });
    std::erase_if(recording.root_tables, [&](const RootTable& t) { return t.compute == compute; });
    std::erase_if(recording.root_constants, [&](const RootConstants& c) { return c.compute == compute; });
}

// Slot 34: binds the native root signature passed at 0x1400327c5.
void __stdcall list_set_graphics_root_signature(void* self, ID3D12RootSignature* root) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    // Recorded only: draws bind the translated root signature.
    // A different root signature invalidates the recorded root arguments.
    if (recording.graphics_root.Get() != root) forget_root_arguments(recording, false);
    recording.graphics_root = root;
}

// Slot 33, SetComputeRootSignature. Layout from the reference console list
// table; no title call site seen yet.
void __stdcall list_set_compute_root_signature(void* self, ID3D12RootSignature* root) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    if (recording.compute_root.Get() != root) forget_root_arguments(recording, true);
    recording.compute_root = root;
}

// Root views carry no size. One dword is the smallest raw access a shader
// can make through them, so the start of that dword must be mapped.
constexpr std::uint64_t kRootViewMinBytes = 4;

void set_root_view(void* self, RootViewKind kind, UINT index, std::uint64_t xbox, bool compute) {
    auto& list = traced(self, __func__);
    std::optional<std::uint64_t> native;
    if (xbox == 0) {
        native = 0;
    } else {
        std::lock_guard guard(list.va_mappings->lock);
        for (const auto& mapping : list.va_mappings->entries)
            if ((native = mapping.translate(xbox, kRootViewMinBytes))) break;
        if (!native)
            for (const auto& mapping : list.va_mappings->entries)
                if (mapping.contains_native(xbox, kRootViewMinBytes)) native = xbox;
    }
    // Root CBVs need the same 256-byte placement as descriptor CBVs; the
    // driver removes the device otherwise.
    if (native && kind == RootViewKind::ConstantBuffer && *native % 256 != 0) {
        eprintln("D3D12: root CBV {} at Xbox VA {:#x} maps to unaligned GPU VA {:#x}", index, xbox, *native);
        native.reset();
    } else if (!native) {
        eprintln("D3D12: root {} view {} at Xbox VA {:#x} has no supported mapping", kind_name(kind), index, xbox);
    }
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    const auto expected = parameter_type(kind);
    ID3D12RootSignature* bound = compute ? recording.compute_root.Get() : recording.graphics_root.Get();
    if (!bound) {
        eprintln("D3D12: root {} view {} bound without a root signature", kind_name(kind), index);
        native.reset();
    } else if (const auto types = root_parameter_types(bound)) {
        if (index >= types->size() || (*types)[index] != expected) {
            const std::string declared = index < types->size() ? std::format("Some({})", static_cast<int>((*types)[index]))
                                                               : "None";
            eprintln("D3D12: root {} view {} at Xbox VA {:#x} does not match root parameter type {}", kind_name(kind),
                     index, xbox, declared);
            native.reset();
        }
    }
    const RootView view{kind, index, native, compute, xbox};
    // Root state is recorded only: dispatches and draws bind it.
    std::erase_if(recording.root_views, [&](const RootView& v) { return v.index == index && v.compute == compute; });
    recording.root_views.push_back(view);
}

// Slot 44: SetGraphicsRootShaderResourceView(root index, GPU VA). At
// 0x140032321 the title loops over a contiguous root range: EDX is the first
// index from [rbp+58h] plus the counter, R8 the address from
// [rsi+r14*8+0DA40h]. Xbox slots past 25 sit four above PC numbering
// (32 -> 28, 34 -> 30, 47 -> 43, 50 -> 46), giving PC slot 40.
void __stdcall list_set_graphics_root_srv(void* self, UINT index, std::uint64_t address) {
    set_root_view(self, RootViewKind::ShaderResource, index, address, false);
}

// Slot 46: SetGraphicsRootUnorderedAccessView, PC slot 42. The loop after
// slot 44, at 0x1400323e0, takes indices from [rbp+5Ah] and addresses from
// [rsi+r14*8+0DA80h] with the same register layout.
void __stdcall list_set_graphics_root_uav(void* self, UINT index, std::uint64_t address) {
    set_root_view(self, RootViewKind::UnorderedAccess, index, address, false);
}

// Slot 47 resolves index views in registered buffer ranges (title VA or native VA).
void __stdcall list_set_index_buffer(void* self, const D3D12_INDEX_BUFFER_VIEW* view) {
    auto& list = traced(self, __func__);
    std::optional<D3D12_INDEX_BUFFER_VIEW> translated;
    if (view && view->SizeInBytes != 0) {
        UINT stride = 0;
        if (view->Format == DXGI_FORMAT_R16_UINT) stride = 2;
        else if (view->Format == DXGI_FORMAT_R32_UINT) stride = 4;
        if (stride) {
            std::lock_guard guard(list.va_mappings->lock);
            std::optional<std::uint64_t> address;
            for (const auto& mapping : list.va_mappings->entries)
                if ((address = mapping.translate(view->BufferLocation, view->SizeInBytes))) break;
            if (!address)
                for (const auto& mapping : list.va_mappings->entries)
                    if (mapping.contains_native(view->BufferLocation, view->SizeInBytes)) address = view->BufferLocation;
            if (address && *address % stride == 0 && view->SizeInBytes % stride == 0)
                translated = D3D12_INDEX_BUFFER_VIEW{*address, view->SizeInBytes, view->Format};
        }
        if (!translated)
            eprintln("D3D12: index buffer at Xbox VA {:#x} has no supported mapping ({} bytes, format {})",
                     view->BufferLocation, view->SizeInBytes, static_cast<int>(view->Format));
    }
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->IASetIndexBuffer(translated ? &*translated : nullptr);
    list.recording->index_view = translated;
}

// Slot 50 uses the PC layout of CPU RTV and DSV handles. Descriptors are
// snapshotted into list-owned heaps so a split can rebind them.
void __stdcall list_set_render_targets(void* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* colors,
                                       BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    if (count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (count != 0 && !colors)) {
        eprintln("D3D12: invalid render target array (count {})", count);
        traps::terminate();
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    ID3D12GraphicsCommandList* native = recording.active.pc();
    auto& targets = recording.render_targets;
    ComPtr<ID3D12Device> device;
    HRESULT hr = native->GetDevice(IID_PPV_ARGS(&device));
    if (SUCCEEDED(hr) && count != 0) {
        if (!targets.colors) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT};
            hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&targets.colors));
        }
        if (SUCCEEDED(hr)) {
            const auto base = targets.colors->GetCPUDescriptorHandleForHeapStart();
            if (contiguous) {
                device->CopyDescriptorsSimple(count, base, colors[0], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            } else {
                const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                for (UINT i = 0; i < count; ++i)
                    device->CopyDescriptorsSimple(1, {base.ptr + std::size_t{i} * increment}, colors[i],
                                                  D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            }
        }
    }
    if (SUCCEEDED(hr) && depth) {
        if (!targets.depth) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
            hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&targets.depth));
        }
        if (SUCCEEDED(hr))
            device->CopyDescriptorsSimple(1, targets.depth->GetCPUDescriptorHandleForHeapStart(), *depth,
                                          D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    }
    if (FAILED(hr)) {
        eprintln("D3D12: could not bind the render targets: 0x{:08x}", static_cast<std::uint32_t>(hr));
        traps::terminate();
    }
    targets.color_count = count;
    targets.depth_bound = depth != nullptr;
    targets.apply(native);
    // Formats for translated pipelines made at draw time.
    DrawTargets formats;
    formats.count = count;
    recording.primary_target = 0;
    const UINT rtv_step = device ? device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV) : 0;
    for (UINT i = 0; i < count && i < 8; ++i) {
        const std::size_t handle = contiguous ? colors[0].ptr + std::size_t{i} * rtv_step : colors[i].ptr;
        if (const auto f = target_format(handle)) {
            formats.colors[i] = f->format;
            formats.samples = f->samples;
            if (i == 0) recording.primary_target = f->resource_id;
        }
    }
    if (depth)
        if (const auto f = target_format(depth->ptr)) formats.depth = f->format, formats.samples = f->samples;
    recording.targets = formats;
}

// Slot 75 records a rasterization override that only takes effect on draws.
// The title passes a boolean at 0x14003281a. PC D3D12 cannot set this flag
// dynamically; a draw requiring it waits for pixel shader translation.
void __stdcall list_set_pixel_shader_depth_force_order(void* self, std::int32_t force) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->force_pixel_depth_order = force != 0;
    if (force) {
        static std::once_flag reported;
        std::call_once(reported, [] { eprintln("D3D12: recorded Xbox pixel shader depth ordering"); });
    }
}

// Slot 126: the caller at 0x140032638 passes a rate and two combiners.
void __stdcall list_set_shading_rate(void* self, D3D12_SHADING_RATE rate, const D3D12_SHADING_RATE_COMBINER* combiners) {
    ShadingRate requested = kFullRate;
    requested.rate = rate;
    if (combiners) {
        requested.combiners[0] = combiners[0];
        requested.combiners[1] = combiners[1];
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    const ShadingRate previous = recording.shading_rate.value_or(kFullRate);
    if (requested == previous) return;
    ComPtr<ID3D12Device> device;
    recording.active.pc()->GetDevice(IID_PPV_ARGS(&device));
    ShadingRate applied = requested;
    if (!(requested == kFullRate) && !(device && shading_rate_supported(requested, device.Get()))) {
        eprintln("D3D12: unsupported shading rate {} with [{}, {}]; using 1x1", static_cast<int>(rate),
                 static_cast<int>(requested.combiners[0]), static_cast<int>(requested.combiners[1]));
        applied = kFullRate;
    }
    if (applied == previous) return;
    if (apply_shading_rate(applied, recording.active.pc())) {
        if (applied == kFullRate) recording.shading_rate.reset();
        else recording.shading_rate = applied;
    } else {
        eprintln("D3D12: could not set shading rate: ID3D12GraphicsCommandList5 unavailable");
    }
}

// Slot 32 binds the shader-visible CBV/SRV/UAV and sampler heaps; the caller
// at 0x144e4cac2 supplies an array of two wrapped heaps.
void __stdcall list_set_descriptor_heaps(void* self, UINT count, void* const* heaps) {
    if (count > 2 || (count != 0 && !heaps)) {
        eprintln("D3D12: invalid SetDescriptorHeaps count or array");
        return;
    }
    std::vector<ComPtr<ID3D12DescriptorHeap>> native;
    ID3D12DescriptorHeap* raw[2] = {};
    for (UINT i = 0; i < count; ++i) {
        if (!heaps[i]) {
            eprintln("D3D12: null shader-visible descriptor heap");
            return;
        }
        raw[i] = native_heap(heaps[i]);
        native.emplace_back(raw[i]);
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->SetDescriptorHeaps(count, raw);
    list.recording->heaps = std::move(native);
}

// Slot 52, ClearRenderTargetView at 0x1450a62d8.
void __stdcall list_clear_render_target(void* self, std::size_t handle, const float* color, UINT count,
                                        const RECT* rects) {
    if (!color || (count != 0 && !rects)) {
        eprintln("D3D12: invalid render target clear arguments");
        fatal();
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->ClearRenderTargetView({handle}, color, count, count ? rects : nullptr);
}

// Slot 146, enhanced barrier groups at 0x14003210d. Each 16-byte group names
// one contiguous array of global, texture or buffer barriers.
void __stdcall list_barrier_groups(void* self, UINT count, const D3D12_BARRIER_GROUP* groups) {
    if (count == 0) return;
    if (count > 4096 || !is_readable_cpu_range(reinterpret_cast<std::uint64_t>(groups), count * sizeof(D3D12_BARRIER_GROUP))) {
        eprintln("D3D12: invalid enhanced barrier group array");
        fatal();
    }
    for (UINT i = 0; i < count; ++i) {
        const auto& group = groups[i];
        std::uint64_t address;
        std::size_t stride;
        switch (group.Type) {
            case D3D12_BARRIER_TYPE_GLOBAL:
                address = reinterpret_cast<std::uint64_t>(group.pGlobalBarriers), stride = sizeof(D3D12_GLOBAL_BARRIER);
                break;
            case D3D12_BARRIER_TYPE_TEXTURE:
                address = reinterpret_cast<std::uint64_t>(group.pTextureBarriers), stride = sizeof(D3D12_TEXTURE_BARRIER);
                break;
            case D3D12_BARRIER_TYPE_BUFFER:
                address = reinterpret_cast<std::uint64_t>(group.pBufferBarriers), stride = sizeof(D3D12_BUFFER_BARRIER);
                break;
            default:
                eprintln("D3D12: unknown enhanced barrier group type {}", static_cast<int>(group.Type));
                fatal();
        }
        if (group.NumBarriers > 4096 || (group.NumBarriers != 0 && !is_readable_cpu_range(address, group.NumBarriers * stride))) {
            eprintln("D3D12: unreadable enhanced barrier payload");
            fatal();
        }
    }
    // PC enhanced barriers: buffer barriers cover whole native buffers (a
    // layer slice is its parent), sync and access bits are limited to those PC
    // defines, and console-only layouts become COMMON. The first distinct
    // shapes are logged.
    constexpr std::uint32_t kSyncBits = 0x81F0FFFFu, kAccessBits = 0x807FFFFFu;
    std::vector<D3D12_BARRIER_GROUP> fixed(groups, groups + count);
    std::vector<std::vector<D3D12_BUFFER_BARRIER>> buffers;
    std::vector<std::vector<D3D12_TEXTURE_BARRIER>> textures;
    std::vector<std::vector<D3D12_GLOBAL_BARRIER>> globals;
    static std::mutex seen_lock;
    static std::set<std::array<std::uint32_t, 8>> seen;
    const auto note = [&](std::uint32_t type, std::uint32_t sb, std::uint32_t sa, std::uint32_t ab, std::uint32_t aa,
                          std::uint32_t lb, std::uint32_t la, std::uint32_t flags) {
        std::lock_guard guard(seen_lock);
        if (seen.size() >= 48 || !seen.insert({type, sb, sa, ab, aa, lb, la, flags}).second) return;
        eprintln("D3D12: barrier type {} sync {:#x}->{:#x} access {:#x}->{:#x} layout {}->{} flags {:#x}", type, sb, sa, ab, aa,
                 static_cast<std::int32_t>(lb), static_cast<std::int32_t>(la), flags);
    };
    const auto layout = [](D3D12_BARRIER_LAYOUT l) {
        const auto v = static_cast<std::uint32_t>(l);
        if (v == 0xffffffffu || v <= 30) return l;  // 31 is console-only (a parked render target)
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 8) eprintln("D3D12: console barrier layout {:#x} taken as COMMON", v);
        return D3D12_BARRIER_LAYOUT_COMMON;
    };
    for (auto& group : fixed) {
        if (group.Type == D3D12_BARRIER_TYPE_BUFFER) {
            auto& list = buffers.emplace_back(group.pBufferBarriers, group.pBufferBarriers + group.NumBarriers);
            for (auto& b : list) {
                note(2, b.SyncBefore, b.SyncAfter, b.AccessBefore, b.AccessAfter, 0, 0, 0);
                if (const BufferSlice* slice = buffer_slice(b.pResource)) b.pResource = slice->parent.Get();
                b.Offset = 0, b.Size = UINT64_MAX;
                b.SyncBefore = static_cast<D3D12_BARRIER_SYNC>(b.SyncBefore & kSyncBits);
                b.SyncAfter = static_cast<D3D12_BARRIER_SYNC>(b.SyncAfter & kSyncBits);
                b.AccessBefore = static_cast<D3D12_BARRIER_ACCESS>(b.AccessBefore & kAccessBits);
                b.AccessAfter = static_cast<D3D12_BARRIER_ACCESS>(b.AccessAfter & kAccessBits);
            }
            group.pBufferBarriers = list.data();
        } else if (group.Type == D3D12_BARRIER_TYPE_TEXTURE) {
            auto& list = textures.emplace_back(group.pTextureBarriers, group.pTextureBarriers + group.NumBarriers);
            for (auto& t : list) {
                note(1, t.SyncBefore, t.SyncAfter, t.AccessBefore, t.AccessAfter, t.LayoutBefore, t.LayoutAfter, t.Flags);
                if (const BufferSlice* slice = buffer_slice(t.pResource)) t.pResource = slice->parent.Get();
                t.SyncBefore = static_cast<D3D12_BARRIER_SYNC>(t.SyncBefore & kSyncBits);
                t.SyncAfter = static_cast<D3D12_BARRIER_SYNC>(t.SyncAfter & kSyncBits);
                t.AccessBefore = static_cast<D3D12_BARRIER_ACCESS>(t.AccessBefore & kAccessBits);
                t.AccessAfter = static_cast<D3D12_BARRIER_ACCESS>(t.AccessAfter & kAccessBits);
                t.LayoutBefore = layout(t.LayoutBefore), t.LayoutAfter = layout(t.LayoutAfter);
            }
            group.pTextureBarriers = list.data();
        } else {
            auto& list = globals.emplace_back(group.pGlobalBarriers, group.pGlobalBarriers + group.NumBarriers);
            for (auto& g : list) {
                note(0, g.SyncBefore, g.SyncAfter, g.AccessBefore, g.AccessAfter, 0, 0, 0);
                g.SyncBefore = static_cast<D3D12_BARRIER_SYNC>(g.SyncBefore & kSyncBits);
                g.SyncAfter = static_cast<D3D12_BARRIER_SYNC>(g.SyncAfter & kSyncBits);
                g.AccessBefore = static_cast<D3D12_BARRIER_ACCESS>(g.AccessBefore & kAccessBits);
                g.AccessAfter = static_cast<D3D12_BARRIER_ACCESS>(g.AccessAfter & kAccessBits);
            }
            group.pGlobalBarriers = list.data();
        }
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    ComPtr<ID3D12GraphicsCommandList7> list7;
    if (FAILED(list.recording->active.pc()->QueryInterface(IID_PPV_ARGS(&list7)))) {
        eprintln("D3D12: enhanced barriers are unavailable");
        fatal();
    }
    list7->Barrier(count, fixed.data());
}

// List slots 131 and 132: pipeline syncs at the top and bottom of the pipe,
// (flags, control, address, size). GTA VI calls them on a new list with
// (0x700000, 0, 0, mask) and (0xC3C0, 0x80020000, 0, mask) (sites 0x142478b9e,
// 0x142478bbf). The Rust port read them as register writes and dropped them;
// the reference's console list table names them syncs. Flags asking for
// shader partial flushes or cache write-back/invalidate order UAV accesses,
// which on PC is a global UAV barrier; render-target and metadata flushes
// need nothing beyond the transitions PC barriers already carry.
void __stdcall list_sync(void* self, std::uint32_t flags, std::uint32_t control, std::uint64_t, std::uint64_t) {
    // CS/VS/PS partial flushes and shader/texture cache write-back/invalidate.
    constexpr std::uint32_t kOrdersUav = 0x00020000 | 0x00040000 | 0x00100000 | 0x00200000 | 0x00400000 |
                                         0x00800000 | 0x01000000 | 0x00000800 | 0x00001000 | 0x00002000;
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        eprintln("D3D12: Xbox pipeline sync (first: flags 0x{:x}, control 0x{:x})", flags, control);
    if (!(flags & kOrdersUav)) return;
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    ID3D12GraphicsCommandList* native = list.recording->active.pc();
    if (native->GetType() == D3D12_COMMAND_LIST_TYPE_COPY) return;
    D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
    barrier.UAV.pResource = nullptr;
    native->ResourceBarrier(1, &barrier);
}

HRESULT __stdcall list_close(void* self) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    if (recording.closed) return E_INVALIDARG;
    HRESULT hr = S_OK;
    const auto& backend = recording.active.backend;
    if (backend->started.load()) {
        hr = backend->result;
        if (SUCCEEDED(hr)) hr = backend->list->Close();
    }
    // An unstarted backend: the title creates and closes empty lists during init.
    recording.closed = SUCCEEDED(hr);
    if (FAILED(hr)) {
        std::string from;
        for (const auto& caller : crash::callers(0, 3)) from += (from.empty() ? "" : " <- ") + caller;
        eprintln("D3D12: command list Close failed: 0x{:08x} (from {}); last calls: {}", static_cast<std::uint32_t>(hr), from, trail_of(list));
    }
    return hr;
}

HRESULT __stdcall list_reset(void* self, void* allocator, void* state) {
    if (!allocator) return E_POINTER;
    auto* object = static_cast<ListObject*>(self);
    auto& list = object->value;
    const auto& owner = com::Object<CommandAllocator>::get(allocator).value;
    ID3D12PipelineState* pso = state ? native_pipeline(state) : nullptr;
    std::lock_guard guard(list.lock);
    const auto& current = *list.recording->active.backend;
    if (owner.kind != current.kind) return E_INVALIDARG;
    // The title can recycle an Xbox allocator while another wrapper still
    // records on it; a native allocator is exclusive to its list.
    auto backend = deferred(current.device.Get(), list.node_mask, owner.kind, pso);
    list.recording = std::make_unique<ListRecording>(std::move(backend), pso);
    object->fields = {};
    return S_OK;
}

// Slot 139 reopens a list with the allocator selected at 0x142474c77. Only a
// null initial state and zero flags are observed at 0x142474cce.
HRESULT __stdcall list_reset_x(void* self, void* allocator, void* initial_state, std::uint64_t flags) {
    if (initial_state || flags) return E_INVALIDARG;
    return list_reset(self, allocator, nullptr);
}

// Slot 71, Write32BitValueBottomOfPipeX. The observed destination at
// 0x144ed46a3 is a DWORD in the CPU profiler's three-frame buffer.
void __stdcall list_write_cpu_marker(void* self, std::uintptr_t address, std::uint32_t value, std::uint32_t mode,
                                     std::uint32_t flags) {
    if (mode != 0 || flags != 0 || !is_writable_marker(address, 4)) {
        eprintln("D3D12: unsupported slot 71 marker destination or mode");
        fatal();
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.markers.emplace_back(Value32Marker{address, value});
}

HRESULT record_timestamp(CommandList& list, std::uintptr_t address) {
    std::lock_guard guard(list.lock);
    auto& active = list.recording->active;
    ID3D12GraphicsCommandList* native = active.pc();
    ComPtr<ID3D12Device> device;
    HRESULT hr = native->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    const D3D12_QUERY_HEAP_DESC query_desc{native->GetType() == D3D12_COMMAND_LIST_TYPE_COPY
                                               ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP
                                               : D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
                                           1, 0};
    ComPtr<ID3D12QueryHeap> query;
    if (FAILED(hr = device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&query)))) return hr;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 8, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> readback;
    if (FAILED(hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_PPV_ARGS(&readback))))
        return hr;
    native->EndQuery(query.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    native->ResolveQueryData(query.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, readback.Get(), 0);
    active.markers.emplace_back(TimestampMarker{address, std::move(query), std::move(readback)});
    return S_OK;
}

// Slot 72, the 64-bit timing marker. The GPU timestamp form is observed at
// 0x142482b31 with zero value and flush arguments and flag 1.
void __stdcall list_write_timestamp(void* self, std::uintptr_t address, std::uint64_t value, std::uint32_t flush,
                                    std::uint32_t flags) {
    if (value != 0 || flush != 0 || flags != 1 || !is_writable_marker(address, 8)) {
        eprintln("D3D12: unsupported slot 72 timestamp destination or mode");
        fatal();
    }
    if (const HRESULT hr = record_timestamp(list_of(self), address); FAILED(hr)) {
        eprintln("D3D12: could not record GPU timestamp: 0x{:08x}", static_cast<std::uint32_t>(hr));
        fatal();
    }
}

// Closes the active segment and continues on a fresh native list that waits
// for `wait` at submission, reapplying the state this layer has bound.
HRESULT split_at_wait(CommandList& list, const ValueWait& wait, std::string& error) {
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    auto& backend = *recording.active.backend;
    if (HRESULT hr = backend.start(); FAILED(hr)) return error = "starting segment", hr;
    if (HRESULT hr = backend.list->Close(); FAILED(hr)) return error = "closing segment", hr;
    ComPtr<ID3D12GraphicsCommandList> next;
    // After the old list is closed, the same allocator can record a new list.
    if (HRESULT hr = backend.device->CreateCommandList(list.node_mask, backend.kind, backend.allocator.Get(),
                                                       recording.initial_pso.Get(), IID_PPV_ARGS(&next));
        FAILED(hr))
        return error = "creating continuation", hr;
    if (!recording.heaps.empty()) {
        std::vector<ID3D12DescriptorHeap*> raw;
        for (const auto& heap : recording.heaps) raw.push_back(heap.Get());
        next->SetDescriptorHeaps(static_cast<UINT>(raw.size()), raw.data());
    }
    if (recording.topology) next->IASetPrimitiveTopology(native_topology(*recording.topology));
    if (!recording.viewports.empty())
        next->RSSetViewports(static_cast<UINT>(recording.viewports.size()), recording.viewports.data());
    if (!recording.scissors.empty())
        next->RSSetScissorRects(static_cast<UINT>(recording.scissors.size()), recording.scissors.data());
    if (recording.blend_factor) next->OMSetBlendFactor(recording.blend_factor->data());
    if (recording.stencil_ref != 0) next->OMSetStencilRef(recording.stencil_ref);
    if (recording.depth_bounds) apply_depth_bounds(*recording.depth_bounds, next.Get());
    if (recording.index_view) next->IASetIndexBuffer(&*recording.index_view);
    if (recording.render_targets.color_count != 0 || recording.render_targets.depth_bound)
        recording.render_targets.apply(next.Get());
    if (!recording.vertex_views.empty())
        next->IASetVertexBuffers(recording.vertex_start, static_cast<UINT>(recording.vertex_views.size()),
                                 recording.vertex_views.data());
    // Root state is bound per dispatch and draw, not replayed.
    if (recording.shading_rate && !apply_shading_rate(*recording.shading_rate, next.Get()))
        return error = "restoring shading rate", E_NOINTERFACE;
    auto continuation = deferred(backend.device.Get(), list.node_mask, backend.kind, recording.initial_pso.Get());
    continuation->adopt(std::move(next), backend.allocator);
    recording.previous.push_back(std::move(recording.active));
    recording.active = ListSegment{std::move(continuation), {}, wait};
    return S_OK;
}

// Slot 74 at 0x142484b0c. The observed comparison, 7, waits for an unsigned
// value at least as large as the reference. The list is split so this wait
// does not hold back commands recorded before it.
void __stdcall list_wait_for_value(void* self, std::uintptr_t address, std::uint32_t comparison,
                                   std::uint64_t reference, std::uint32_t flags) {
    if (comparison != 7 || flags != 1 || !is_writable_marker(address, 8)) {
        eprintln("D3D12: unsupported slot 74 wait address, comparison or flags");
        fatal();
    }
    std::string error;
    if (const HRESULT hr = split_at_wait(list_of(self), {address, reference}, error); FAILED(hr)) {
        eprintln("D3D12: could not split command list at memory wait: {}: 0x{:08x}", error,
                 static_cast<std::uint32_t>(hr));
        fatal();
    }
}

// ---- Slots from the console list table ----------------------------------------
//
// Slot numbers below follow the console's list layout: PC numbering through
// slot 25, four console slots (queries) before SetDescriptorHeaps at 32, and
// every slot from 59 on two later in newer titles such as GTA VI. That layout
// was cross-checked against the reference project's console list table
// (VIctory-family list.rs, GPL-3.0, read for layout only; no code taken) and
// agrees with every slot already confirmed at a GTA VI call site (44, 46, 47,
// 48, 70-75, 126, 131/132, 139, 142, 146). Slots marked "site pending" have no
// observed title call yet; each forwards its PC method with the PC argument
// layout, so a mismatch shows up as a D3D12 error, never silent success.

// Resolves a title GPU address in the list's registered ranges (title VA or
// native VA), as index buffers do.
std::optional<std::uint64_t> translate_range(CommandList& list, std::uint64_t address, std::uint64_t bytes) {
    std::lock_guard guard(list.va_mappings->lock);
    for (const auto& mapping : list.va_mappings->entries)
        if (const auto native = mapping.translate(address, bytes)) return native;
    for (const auto& mapping : list.va_mappings->entries)
        if (mapping.contains_native(address, bytes)) return address;
    return std::nullopt;
}

// A resource the title passes: a native resource, or a layer slice, which
// is the slice's parent at the slice's offset.
struct ResolvedResource {
    ID3D12Resource* resource;
    std::uint64_t offset;
    bool slice;
};
ResolvedResource resolve_resource(void* resource) {
    if (const BufferSlice* slice = buffer_slice(resource)) return {slice->parent.Get(), slice->offset, true};
    return {static_cast<ID3D12Resource*>(resource), 0, false};
}

// Slot 48: IASetVertexBuffers(start, count, views). At 0x140032960 the title
// passes edx = 0, r8d = count and r9 = 16-byte {u64 location, u32 size, u32
// stride} entries built at 0x1400328dc: the PC D3D12_VERTEX_BUFFER_VIEW.
void __stdcall list_set_vertex_buffers(void* self, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    auto& list = traced(self, __func__);
    std::vector<D3D12_VERTEX_BUFFER_VIEW> translated;
    bool unmapped = false;
    if (views) {
        for (UINT i = 0; i < count; ++i) {
            D3D12_VERTEX_BUFFER_VIEW view = views[i];
            if (view.BufferLocation != 0 && view.SizeInBytes != 0) {
                if (const auto native = translate_range(list, view.BufferLocation, view.SizeInBytes)) {
                    view.BufferLocation = *native;
                } else {
                    static std::atomic<int> logged{0};
                    if (logged.fetch_add(1) < 8)
                        eprintln("D3D12: vertex buffer {} at Xbox VA {:#x} ({} bytes) has no supported mapping", start + i,
                                 view.BufferLocation, view.SizeInBytes);
                    view = {};
                    unmapped = true;
                }
            }
            translated.push_back(view);
        }
    }
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    recording.active.pc()->IASetVertexBuffers(start, count, views ? translated.data() : nullptr);
    recording.vertex_start = start;
    recording.vertex_views = std::move(translated);
    recording.vertex_unmapped = unmapped;
}

void set_table(void* self, bool compute, UINT index, std::uint64_t handle) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    const RootTable table{compute, index, handle};

    std::erase_if(recording.root_tables, [&](const RootTable& t) { return t.compute == compute && t.index == index; });
    recording.root_tables.push_back(table);
}

// Slots 35/36: Set{Compute,Graphics}RootDescriptorTable(index, GPU handle).
// The handle can be a native shader-visible heap handle or a guest alias.
void __stdcall list_set_compute_table(void* self, UINT index, std::uint64_t handle) { set_table(self, true, index, handle); }
void __stdcall list_set_graphics_table(void* self, UINT index, std::uint64_t handle) { set_table(self, false, index, handle); }

void set_constants(void* self, bool compute, UINT index, UINT count, const UINT* values, UINT offset) {
    if (count != 0 && !values) return;
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;

    auto found = std::find_if(recording.root_constants.begin(), recording.root_constants.end(),
                              [&](const RootConstants& c) { return c.compute == compute && c.index == index; });
    if (found == recording.root_constants.end()) found = recording.root_constants.insert(found, {compute, index, {}});
    for (UINT i = 0; i < count; ++i) found->values[offset + i] = values[i];
}

// Slots 37/38: Set{Compute,Graphics}Root32BitConstant(index, value, offset). Site pending.
void __stdcall list_set_compute_constant(void* self, UINT index, UINT value, UINT offset) {
    set_constants(self, true, index, 1, &value, offset);
}
void __stdcall list_set_graphics_constant(void* self, UINT index, UINT value, UINT offset) {
    set_constants(self, false, index, 1, &value, offset);
}
// Slots 39/40: Set{Compute,Graphics}Root32BitConstants(index, count, values, offset). Site pending.
void __stdcall list_set_compute_constants(void* self, UINT index, UINT count, const UINT* values, UINT offset) {
    set_constants(self, true, index, count, values, offset);
}
void __stdcall list_set_graphics_constants(void* self, UINT index, UINT count, const UINT* values, UINT offset) {
    set_constants(self, false, index, count, values, offset);
}

// Slots 41/42: root CBVs; 43/45: compute root SRV/UAV (44/46 are the graphics
// forms confirmed at 0x140032321 and 0x1400323e0). Site pending for these.
void __stdcall list_set_compute_root_cbv(void* self, UINT index, std::uint64_t address) {
    set_root_view(self, RootViewKind::ConstantBuffer, index, address, true);
}
void __stdcall list_set_graphics_root_cbv(void* self, UINT index, std::uint64_t address) {
    set_root_view(self, RootViewKind::ConstantBuffer, index, address, false);
}
void __stdcall list_set_compute_root_srv(void* self, UINT index, std::uint64_t address) {
    set_root_view(self, RootViewKind::ShaderResource, index, address, true);
}
void __stdcall list_set_compute_root_uav(void* self, UINT index, std::uint64_t address) {
    set_root_view(self, RootViewKind::UnorderedAccess, index, address, true);
}

// Binds the recorded compute root state for a dispatch: the translated root
// signature, translation heap and root constants for a translated pipeline,
// or the title's root signature and arguments for a PC one. Returns false
// after logging when the state cannot be expressed.
bool bind_compute(ListRecording& recording, ID3D12GraphicsCommandList* native, const char* call) {
    if (const auto& t = recording.compute_translation) {
        // A draw since may have bound a graphics pipeline.
        if (recording.initial_pso) native->SetPipelineState(recording.initial_pso.Get());
        RootArguments args;
        for (const auto& table : recording.root_tables)
            if (table.compute) args.tables[table.index] = table.handle;
        for (const auto& constants : recording.root_constants)
            if (constants.compute) args.constants[constants.index] = constants.values;
        for (const auto& view : recording.root_views)
            if (view.compute) args.views[view.index] = {view.xbox, view.native};
        ID3D12DescriptorHeap *resources = nullptr, *samplers = nullptr;
        for (const auto& heap : recording.heaps)
            (heap->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? samplers : resources) = heap.Get();
        std::string why;
        if (!bind_translated(native, *t, args, resources, samplers, why)) {
            eprintln("D3D12: {} with translated shader {:016x} blocked: {}", call, t->key, why);
            return false;
        }
        return true;
    }
    if (recording.compute_root) native->SetComputeRootSignature(recording.compute_root.Get());
    for (const auto& view : recording.root_views)
        if (view.compute) view.apply(native);
    for (const auto& table : recording.root_tables)
        if (table.compute) table.apply(native);
    for (const auto& constants : recording.root_constants)
        if (constants.compute) constants.apply(native);
    return true;
}

// Rebinds the title's heaps after a translated dispatch bound the translation heap.
void restore_heaps(ListRecording& recording, ID3D12GraphicsCommandList* native) {
    if ((!recording.compute_translation && !recording.graphics_translation) || recording.heaps.empty()) return;
    std::vector<ID3D12DescriptorHeap*> raw;
    for (const auto& heap : recording.heaps) raw.push_back(heap.Get());
    native->SetDescriptorHeaps(static_cast<UINT>(raw.size()), raw.data());
}

// Binds a translated draw. False skips the draw: its pipeline is still
// compiling or failed, or its state cannot be expressed (logged).
bool bind_draw(ListRecording& recording, ID3D12GraphicsCommandList* native, const char* call, const DrawArguments& draw) {
    auto& t = *recording.graphics_translation;
    if (t.state.load() != 1) {
        if (recording.skipped_draws++ == 0 && t.state.load() < 0)
            eprintln("D3D12: {} skipped: graphics pipeline {:016x} not translated ({})", call, t.key, t.why);
        return false;
    }
    RootArguments args;
    for (const auto& table : recording.root_tables)
        if (!table.compute) args.tables[table.index] = table.handle;
    for (const auto& constants : recording.root_constants)
        if (!constants.compute) args.constants[constants.index] = constants.values;
    for (const auto& view : recording.root_views)
        if (!view.compute) args.views[view.index] = {view.xbox, view.native};
    ID3D12DescriptorHeap *resources = nullptr, *samplers = nullptr;
    for (const auto& heap : recording.heaps)
        (heap->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? samplers : resources) = heap.Get();
    D3D12_PRIMITIVE_TOPOLOGY_TYPE type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (recording.topology) {
        const int p = static_cast<int>(*recording.topology);
        type = p == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
               : (p == 2 || p == 3 || p == 10 || p == 11) ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
               : p >= 33 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                         : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
    std::string why;
    auto translated_draw = draw;
    translated_draw.rectangle_list = recording.topology == kXboxRectangleList;
    if (!bind_graphics(native, t, args, recording.vertex_views, resources, samplers, recording.targets, type, translated_draw, why)) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 16) eprintln("D3D12: {} skipped: graphics pipeline {:016x}: {}", call, t.key, why);
        return false;
    }
    static std::once_flag first;
    std::call_once(first, [&] { eprintln("D3D12: recording translated {} with graphics pipeline {:016x}", call, t.key); });
    static const bool trace = config::get_bool("Debug", "TraceGraphicsTables", false);
    static std::atomic<unsigned> traced{0};
    if (trace && traced.fetch_add(1) < 12) {
        eprintln("D3D12: graphics pipeline {:016x} primary target {:#x} viewports {} scissors {} vertex buffers {} topology {}",
            t.key, recording.primary_target, recording.viewports.size(), recording.scissors.size(), recording.vertex_views.size(),
            recording.topology ? static_cast<unsigned>(*recording.topology) : 0);
        if (!recording.viewports.empty()) {
            const auto& v = recording.viewports.front();
            eprintln("D3D12: first viewport x {} y {} width {} height {} depth {}..{}", v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth);
        }
        if (!recording.scissors.empty()) {
            const auto& s = recording.scissors.front();
            eprintln("D3D12: first scissor ({}, {}) to ({}, {})", s.left, s.top, s.right, s.bottom);
        }
    }
    return true;
}

// Slot 14: Dispatch(x, y, z). Site pending.
void __stdcall list_dispatch(void* self, UINT x, UINT y, UINT z) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    ID3D12GraphicsCommandList* native = recording.draw_list("Dispatch", std::nullopt, true);
    if (!bind_compute(recording, native, "Dispatch")) traps::terminate();
    native->Dispatch(x, y, z);
    restore_heaps(recording, native);
}

// Slot 26: ResourceBarrier(count, barriers) with the PC barrier layout. Barriers
// naming a layer slice act on its parent buffer; duplicates collapse. The
// console method returns a UINT, 0 in the reference's handler. Site pending.
UINT __stdcall list_resource_barrier(void* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    if (count == 0) return 0;
    if (!barriers || count > 4096) {
        eprintln("D3D12: invalid ResourceBarrier array (count {})", count);
        fatal();
    }
    std::vector<D3D12_RESOURCE_BARRIER> native(barriers, barriers + count);
    for (auto& barrier : native) {
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
            barrier.Transition.pResource = resolve_resource(barrier.Transition.pResource).resource;
        else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
            barrier.UAV.pResource = resolve_resource(barrier.UAV.pResource).resource;
        else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            barrier.Aliasing.pResourceBefore = resolve_resource(barrier.Aliasing.pResourceBefore).resource;
            barrier.Aliasing.pResourceAfter = resolve_resource(barrier.Aliasing.pResourceAfter).resource;
        }
    }
    // Several slices of one parent produce identical transitions: keep one.
    std::vector<D3D12_RESOURCE_BARRIER> unique;
    for (const auto& barrier : native) {
        const bool duplicate = std::any_of(unique.begin(), unique.end(), [&](const D3D12_RESOURCE_BARRIER& u) {
            return std::memcmp(&u, &barrier, sizeof barrier) == 0;
        });
        if (!duplicate) unique.push_back(barrier);
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->ResourceBarrier(static_cast<UINT>(unique.size()), unique.data());
    return 0;
}

// Slot 15: CopyBufferRegion(dst, dstOffset, src, srcOffset, bytes). Site pending.
void __stdcall list_copy_buffer_region(void* self, void* dst, UINT64 dst_offset, void* src, UINT64 src_offset,
                                       UINT64 bytes) {
    const auto d = resolve_resource(dst), s = resolve_resource(src);
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->CopyBufferRegion(d.resource, d.offset + dst_offset, s.resource, s.offset + src_offset,
                                                  bytes);
}

D3D12_TEXTURE_COPY_LOCATION resolve_location(const D3D12_TEXTURE_COPY_LOCATION& location) {
    D3D12_TEXTURE_COPY_LOCATION out = location;
    const auto resolved = resolve_resource(location.pResource);
    out.pResource = resolved.resource;
    if (resolved.slice) {
        if (location.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
            eprintln("D3D12: a buffer slice used as a subresource copy location");
            fatal();
        }
        out.PlacedFootprint.Offset += resolved.offset;
    }
    return out;
}

// Slot 16: CopyTextureRegion(dst, x, y, z, src, box). Site pending.
void __stdcall list_copy_texture_region(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                        const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    if (!dst || !src) return;
    const auto d = resolve_location(*dst), s = resolve_location(*src);
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->CopyTextureRegion(&d, x, y, z, &s, box);
}

// Slot 17: CopyResource(dst, src). Whole-resource copies of slices would copy
// their parents, so they are refused with a diagnostic. Site pending.
void __stdcall list_copy_resource(void* self, void* dst, void* src) {
    const auto d = resolve_resource(dst), s = resolve_resource(src);
    if (d.slice || s.slice) {
        eprintln("D3D12: CopyResource on a buffer slice needs CopyBufferRegion semantics");
        fatal();
    }
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->CopyResource(d.resource, s.resource);
}

// Slot 51: ClearDepthStencilView(handle, flags, depth, stencil, count, rects). Site pending.
void __stdcall list_clear_depth_stencil(void* self, std::size_t handle, D3D12_CLEAR_FLAGS flags, FLOAT depth,
                                        UINT8 stencil, UINT count, const RECT* rects) {
    if (count != 0 && !rects) return;
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->ClearDepthStencilView({handle}, flags, depth, stencil, count, count ? rects : nullptr);
}

ID3D12Resource* whole_resource(void* resource, const char* call) {
    const auto resolved = resolve_resource(resource);
    if (resolved.slice) {
        eprintln("D3D12: {} on a buffer slice would touch its whole parent", call);
        fatal();
    }
    return resolved.resource;
}

// Slots 53/54: ClearUnorderedAccessView{Uint,Float}(gpu, cpu, resource, values,
// count, rects). Site pending.
void __stdcall list_clear_uav_uint(void* self, std::uint64_t gpu, std::size_t cpu, void* resource, const UINT* values,
                                   UINT count, const RECT* rects) {
    ID3D12Resource* native = whole_resource(resource, "ClearUnorderedAccessViewUint");
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->ClearUnorderedAccessViewUint({gpu}, {native_cpu_descriptor(cpu)}, native, values, count, rects);
}
void __stdcall list_clear_uav_float(void* self, std::uint64_t gpu, std::size_t cpu, void* resource, const FLOAT* values,
                                    UINT count, const RECT* rects) {
    ID3D12Resource* native = whole_resource(resource, "ClearUnorderedAccessViewFloat");
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->ClearUnorderedAccessViewFloat({gpu}, {native_cpu_descriptor(cpu)}, native, values, count, rects);
}

// Slots 28/29: Begin/EndQuery(heap, type, index); 30: ResolveQueryData(heap,
// type, start, count, dst, offset). Query heaps are native. Site pending.
void __stdcall list_begin_query(void* self, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->BeginQuery(heap, type, index);
}
void __stdcall list_end_query(void* self, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) {
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->EndQuery(heap, type, index);
}
void __stdcall list_resolve_queries(void* self, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT start, UINT count,
                                    void* dst, UINT64 offset) {
    const auto d = resolve_resource(dst);
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    list.recording->active.pc()->ResolveQueryData(heap, type, start, count, d.resource, d.offset + offset);
}

// Slot 61 (59 + 2 in newer titles): ExecuteIndirect(signature, maxCount,
// args, argsOffset, countBuffer, countOffset). Command signatures are native
// (device slot 41). Site pending.
void __stdcall list_execute_indirect(void* self, ID3D12CommandSignature* signature, UINT max_count, void* args,
                                     UINT64 args_offset, void* count_buffer, UINT64 count_offset) {
    const auto a = resolve_resource(args), c = resolve_resource(count_buffer);
    auto& list = traced(self, __func__);
    std::lock_guard guard(list.lock);
    auto& recording = *list.recording;
    // With a translated compute pipeline bound this is an indirect dispatch.
    const bool translated = recording.compute_translation != nullptr;
    ID3D12GraphicsCommandList* native = recording.draw_list("ExecuteIndirect", std::nullopt, translated);
    if (translated && !bind_compute(recording, native, "ExecuteIndirect")) traps::terminate();
    native->ExecuteIndirect(signature, max_count, a.resource, a.offset + args_offset, c.resource,
                            c.resource ? c.offset + count_offset : 0);
    if (translated) restore_heaps(recording, native);
}

// Command list slots in PC numbering where they match, Xbox numbering after.
const std::uintptr_t* list_vtable() {
    static const std::uintptr_t* table = [] {
        auto* entries = new std::vector<std::uintptr_t>(kListSlots, 0);
        const std::pair<std::size_t, std::uintptr_t> methods[] = {
            {0, com::fn(&list_query_interface)},
            {1, com::fn(&list_add_ref)},
            {2, com::fn(&list_release)},
            {9, com::fn(&list_close)},
            {10, com::fn(&list_reset)},
            {12, com::fn(&list_draw_instanced)},
            {13, com::fn(&list_draw_indexed_instanced)},
            {20, com::fn(&list_set_primitive_topology)},
            {21, com::fn(&list_set_viewports)},
            {22, com::fn(&list_set_scissors)},
            {23, com::fn(&list_set_blend_factor)},
            {24, com::fn(&list_set_stencil_ref)},
            {25, com::fn(&list_set_pipeline_state)},
            {32, com::fn(&list_set_descriptor_heaps)},
            {34, com::fn(&list_set_graphics_root_signature)},
            {44, com::fn(&list_set_graphics_root_srv)},
            {46, com::fn(&list_set_graphics_root_uav)},
            {47, com::fn(&list_set_index_buffer)},
            {50, com::fn(&list_set_render_targets)},
            {52, com::fn(&list_clear_render_target)},
            {70, com::fn(&list_set_depth_bounds)},
            {71, com::fn(&list_write_cpu_marker)},
            {72, com::fn(&list_write_timestamp)},
            {74, com::fn(&list_wait_for_value)},
            {75, com::fn(&list_set_pixel_shader_depth_force_order)},
            {126, com::fn(&list_set_shading_rate)},
            {131, com::fn(&list_sync)},
            {132, com::fn(&list_sync)},
            {139, com::fn(&list_reset_x)},
            {142, com::fn(&list_set_quad_sample_mask)},
            {146, com::fn(&list_barrier_groups)},
            {14, com::fn(&list_dispatch)},
            {15, com::fn(&list_copy_buffer_region)},
            {16, com::fn(&list_copy_texture_region)},
            {17, com::fn(&list_copy_resource)},
            {26, com::fn(&list_resource_barrier)},
            {28, com::fn(&list_begin_query)},
            {29, com::fn(&list_end_query)},
            {30, com::fn(&list_resolve_queries)},
            {33, com::fn(&list_set_compute_root_signature)},
            {35, com::fn(&list_set_compute_table)},
            {36, com::fn(&list_set_graphics_table)},
            {37, com::fn(&list_set_compute_constant)},
            {38, com::fn(&list_set_graphics_constant)},
            {39, com::fn(&list_set_compute_constants)},
            {40, com::fn(&list_set_graphics_constants)},
            {41, com::fn(&list_set_compute_root_cbv)},
            {42, com::fn(&list_set_graphics_root_cbv)},
            {43, com::fn(&list_set_compute_root_srv)},
            {45, com::fn(&list_set_compute_root_uav)},
            {48, com::fn(&list_set_vertex_buffers)},
            {51, com::fn(&list_clear_depth_stencil)},
            {53, com::fn(&list_clear_uav_uint)},
            {54, com::fn(&list_clear_uav_float)},
            {61, com::fn(&list_execute_indirect)},
        };
        for (const auto& [slot, address] : methods) (*entries)[slot] = address;
        com::fill_traps("ID3D12GraphicsCommandListX", *entries);
        return entries->data();
    }();
    return table;
}

// Device slot 12, CreateCommandList(nodeMask, type, allocator, initialState,
// REFIID, void**). The allocator and any supplied PSO are layer objects.
HRESULT __stdcall create_command_list(void* self, UINT node_mask, std::int32_t kind, void* allocator, void* state,
                                      const void* iid, void** out) {
    if (!allocator || !out) return E_POINTER;
    Device& dev = device(self);
    const auto type = static_cast<D3D12_COMMAND_LIST_TYPE>(kind);
    if (com::Object<CommandAllocator>::get(allocator).value.kind != type) return E_INVALIDARG;
    ID3D12PipelineState* pso = state ? native_pipeline(state) : nullptr;
    CommandList list;
    list.recording = std::make_unique<ListRecording>(deferred(dev.pc.Get(), node_mask, type, pso), pso);
    list.node_mask = node_mask;
    list.va_mappings = dev.va_mappings;
    *out = make_list(std::move(list), com::read_iid(iid));
    return S_OK;
}

// Device slot 73, an Xbox command-list constructor: (const DESC*, allocator,
// initial state, REFIID, void**) with a 16-byte description {0, 2, 1, 0}
// (0x14615c190) and a DIRECT allocator (site 0x142478b71). Read as type at
// +0 and node mask at +8, matching that allocator.
// FILL: name the description fields from the GDK's d3d12_x.h.
HRESULT __stdcall create_command_list_x(void* self, const std::int32_t* desc, void* allocator, void* state,
                                        const void* iid, void** out) {
    if (!desc) return E_POINTER;
    const std::int32_t kind = desc[0], node = desc[2];
    return create_command_list(self, node <= 1 ? static_cast<UINT>(node) : 0, kind, allocator, state, iid, out);
}

}  // namespace

void queue_execute(ID3D12CommandQueue* queue, UINT count, void* const* lists) {
    if (count == 0) return;
    if (count > 4096 || !lists) {
        eprintln("D3D12: invalid ExecuteCommandLists array");
        return;
    }
    std::vector<ID3D12CommandList*> native;
    // Segments, pipelines and heaps stay alive until the GPU completes them.
    std::vector<std::shared_ptr<SegmentBackend>> keep_backends;
    std::vector<ComPtr<ID3D12PipelineState>> keep_pipelines;
    std::vector<ComPtr<ID3D12DescriptorHeap>> keep_heaps;
    std::string error;
    const auto flush = [&] {
        if (!native.empty()) queue->ExecuteCommandLists(static_cast<UINT>(native.size()), native.data());
        native.clear();
    };
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) {
            eprintln("D3D12: null command list in ExecuteCommandLists");
            return;
        }
        auto& list = list_of(lists[i]);
        std::vector<ListSegment> segments;
        {
            std::lock_guard guard(list.lock);
            const auto& recording = *list.recording;
            if (!recording.closed) {
                eprintln("D3D12: cannot submit a command list before Close");
                traps::terminate();
            }
            segments = recording.previous;
            segments.push_back(recording.active);
            keep_pipelines.insert(keep_pipelines.end(), recording.pipeline_history.begin(), recording.pipeline_history.end());
            keep_heaps.insert(keep_heaps.end(), recording.heaps.begin(), recording.heaps.end());
        }
        for (const auto& segment : segments) {
            keep_backends.push_back(segment.backend);
            if (segment.wait) {
                flush();
                if (!segment.wait->until_ready(error)) {
                    eprintln("D3D12: command-list memory wait failed: {}", error);
                    traps::terminate();
                }
            }
            if (segment.backend->started.load() && SUCCEEDED(segment.backend->result))
                native.push_back(segment.backend->list.Get());
            if (!segment.markers.empty()) {
                flush();
                bool ok = wait_for_queue(queue, error);
                for (const auto& marker : segment.markers) ok = ok && publish(marker, error);
                if (!ok) {
                    eprintln("D3D12: CPU marker completion failed: {}", error);
                    traps::terminate();
                }
            }
        }
    }
    if (!native.empty()) {
        flush();
        if (!wait_for_queue(queue, error)) {
            eprintln("D3D12: command-list completion failed: {}", error);
            traps::terminate();
        }
    }
}

Slots list_slots() {
    return {
        {9, com::fn(&create_command_allocator)},
        {12, com::fn(&create_command_list)},
        {73, com::fn(&create_command_list_x)},
    };
}

}  // namespace xc::d3d12x
