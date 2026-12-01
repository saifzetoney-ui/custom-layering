// Command queues, fences and frame pacing on the Xbox device. Port of the
// queue, fence and pacing sections of src/d3d12x.rs. Submission of the
// layer's command lists lives with them in d3d12_list.cpp.
#include "core/d3d12_device.h"
#include "core/config.h"
#include "core/present.h"
#include "core/text.h"
#include "core/traps.h"
#include "core/xmem.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

namespace xc::d3d12x {

namespace {

constexpr std::size_t kQueueSlots = 64;
constexpr std::size_t kFenceSlots = 24;

// ---- Fences -------------------------------------------------------------------

// A CPU-readable copy of the native fence value, for the title's inline reads.
struct FenceMirror {
    std::atomic<std::uint64_t> value;
    std::mutex refresh_lock;
    std::uint64_t refresh(ID3D12Fence* native) {
        std::lock_guard guard(refresh_lock);
        const std::uint64_t completed = native->GetCompletedValue();
        value.store(completed, std::memory_order_release);
        return completed;
    }
};

struct Fence {
    ComPtr<ID3D12Fence> pc;
    std::shared_ptr<FenceMirror> mirror;
    std::once_flag watcher;
    bool watching = false;
};

ID3D12Fence* native_fence(void* wrapped) { return com::Object<Fence>::get(wrapped).value.pc.Get(); }

UINT64 __stdcall fence_completed_value(void* self) {
    auto& fence = com::Object<Fence>::get(self).value;
    return fence.mirror->refresh(fence.pc.Get());
}

// Slot 12 exposes a stable address for the inline CPU reads at 0x144fb0aec.
// The native fence still owns queue waits and signals; a watcher thread keeps
// the copy current while the fence lives.
const std::uint64_t* __stdcall fence_value_address(void* self) {
    auto& fence = com::Object<Fence>::get(self).value;
    fence.mirror->refresh(fence.pc.Get());
    std::call_once(fence.watcher, [&] {
        std::weak_ptr<FenceMirror> weak = fence.mirror;
        ComPtr<ID3D12Fence> native = fence.pc;
        try {
            std::thread([weak, native] {
                while (auto mirror = weak.lock()) {
                    if (mirror->refresh(native.Get()) == UINT64_MAX) break;
                    mirror.reset();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }).detach();
            fence.watching = true;
        } catch (const std::system_error& error) {
            eprintln("D3D12: could not start the fence mirror: {}", error.what());
        }
    });
    if (!fence.watching) traps::terminate();
    return reinterpret_cast<const std::uint64_t*>(&fence.mirror->value);
}

HRESULT __stdcall fence_set_event(void* self, UINT64 value, HANDLE event) {
    return native_fence(self)->SetEventOnCompletion(value, event);
}

HRESULT __stdcall fence_signal(void* self, UINT64 value) {
    auto& fence = com::Object<Fence>::get(self).value;
    const HRESULT hr = fence.pc->Signal(value);
    if (SUCCEEDED(hr)) fence.mirror->refresh(fence.pc.Get());
    return hr;
}

// Fence slots 8-10 in PC ID3D12Fence numbering, plus the Xbox value address.
const std::uintptr_t* fence_vtable() {
    static const std::uintptr_t* table = com::vtable<Fence>(
        "ID3D12FenceX", kFenceSlots,
        {{8, com::fn(&fence_completed_value)}, {9, com::fn(&fence_set_event)}, {10, com::fn(&fence_signal)},
         {12, com::fn(&fence_value_address)}});
    return table;
}

// Device slot 36, CreateFence(UINT64 initial, D3D12_FENCE_FLAGS, REFIID,
// void**): GTA VI passes 0 and D3D12_FENCE_FLAG_SHARED (site 0x141d0b2fa).
HRESULT __stdcall create_fence(void* self, UINT64 initial, std::int32_t flags, const void* iid, void** out) {
    if (!out) return E_POINTER;
    ComPtr<ID3D12Fence> fence;
    const HRESULT hr =
        device(self).pc->CreateFence(initial, static_cast<D3D12_FENCE_FLAGS>(flags), IID_PPV_ARGS(&fence));
    if (FAILED(hr)) return hr;
    auto mirror = std::make_shared<FenceMirror>();
    mirror->value.store(initial);
    auto* object = new com::Object<Fence>{fence_vtable(), 1, com::read_iid(iid), "ID3D12FenceX", {}};
    object->value.pc = std::move(fence);
    object->value.mirror = std::move(mirror);
    *out = object;
    return S_OK;
}

// ---- Queues -------------------------------------------------------------------

struct CommandQueue {
    ComPtr<ID3D12CommandQueue> pc;
    std::mutex presenter_lock;
    std::optional<present::Presenter> presenter;
};

// Queue slots 16/17 map the wrapped fence onto the native timeline.
HRESULT __stdcall queue_signal(void* self, void* wrapped, UINT64 value) {
    if (!wrapped) return E_POINTER;
    return com::Object<CommandQueue>::get(self).value.pc->Signal(native_fence(wrapped), value);
}

HRESULT __stdcall queue_wait(void* self, void* wrapped, UINT64 value) {
    if (!wrapped) return E_POINTER;
    return com::Object<CommandQueue>::get(self).value.pc->Wait(native_fence(wrapped), value);
}

// Slot 18, GetTimestampFrequency. The caller at 0x1424841a6 divides a time
// conversion constant by the returned ticks per second.
HRESULT __stdcall queue_timestamp_frequency(void* self, UINT64* out) {
    if (!out) return E_POINTER;
    *out = 0;
    return com::Object<CommandQueue>::get(self).value.pc->GetTimestampFrequency(out);
}

// Slot 10 submits the wrapped lists. CPU-only markers are published only
// after the GPU finishes the lists that recorded them.
void __stdcall queue_execute_lists(void* self, UINT count, void* const* lists) {
    queue_execute(com::Object<CommandQueue>::get(self).value.pc.Get(), count, lists);
}

// Slot 35 at 0x1424821dd submits lists with an Xbox frame token and flags.
// Windows orders the lists on the underlying queue; presentation and token
// scheduling are separate and not yet mapped.
void __stdcall queue_execute_x(void* self, UINT count, void* const* lists, std::uint64_t, std::uint32_t flags) {
    if (flags & ~3u) {
        eprintln("D3D12: unsupported ExecuteCommandLists2X flags {:#x}", flags);
        traps::terminate();
    }
    queue_execute_lists(self, count, lists);
}

// The ranges mapped from a destination address on (CopyPageMappingsBatchX).
struct PageRange {
    std::uint32_t kind, start, count;
};
struct PageBatch {
    std::uint64_t destination;
    std::uint32_t count;
    const PageRange* ranges;
};
constexpr std::uint64_t kMappedPage = 64 << 10;

// Slot 31 (+0xf8), CopyPageMappingsBatchX(count, batches, pool, pool pages,
// flags): maps pages of a pool (memory the title mapped physical pages into)
// at the batches' addresses. GTA VI streams into pool pages and maps them into
// its tiled heap this way, right after XMemMapPhysicalPagesScatter (call at
// 0x140f2cc7f, scatter at 0x140f2cc3e). Range kinds: 0 maps `count` pool
// pages from `start`, 1 repeats pool page `start` `count` times, 2 unmaps,
// 3 leaves the pages as they are. Named and laid out as in the reference
// project's queue table. Done at once on the CPU mappings (xmem). GPU views of
// tiled resources are not mirrored yet: the title's textures are committed
// PC resources, so a remap does not reach them; this is logged once.
HRESULT __stdcall copy_page_mappings(void*, UINT count, const PageBatch* batches, std::uint64_t pool,
                                     std::uint32_t pool_pages, std::uint32_t) {
    if (count > 0 && !batches) return E_INVALIDARG;
    static std::once_flag noted;
    std::call_once(noted, [] {
        eprintln("D3D12: CopyPageMappingsBatchX remaps CPU pages; GPU tiled-resource mappings are not mirrored yet");
    });
    bool ok = true;
    for (UINT b = 0; b < count; ++b) {
        const PageBatch& batch = batches[b];
        if (!batch.ranges) continue;
        std::uint64_t at = batch.destination;
        for (std::uint32_t r = 0; r < batch.count; ++r) {
            const PageRange& range = batch.ranges[r];
            const std::uint64_t len = std::uint64_t{range.count} * kMappedPage;
            const auto inside = [&](std::uint32_t pages) {
                return std::uint64_t{range.start} + pages <= pool_pages;
            };
            const std::uint64_t source = pool + std::uint64_t{range.start} * kMappedPage;
            switch (range.kind) {
                case 0: ok &= inside(range.count) && xmem::alias_pages(at, source, len); break;
                case 1:
                    if (!inside(1)) { ok = false; break; }
                    for (std::uint32_t k = 0; k < range.count; ++k)
                        ok &= xmem::alias_pages(at + k * kMappedPage, source, kMappedPage);
                    break;
                case 2: ok &= xmem::alias_pages(at, 0, len); break;
                case 3: break;
                default: ok = false;
            }
            at += len;
        }
    }
    if (!ok) {
        static std::once_flag logged;
        std::call_once(logged, [&] { eprintln("D3D12: a page mapping failed (pool {:#x})", pool); });
    }
    return S_OK;
}

// PresentX plane: the title builds 72-byte planes at 0x14248232d.
struct PresentPlane {
    std::uint64_t token;
    std::uint32_t count;
    void* const* resources;
    const RECT* source;
    const float (*placement)[4];
    std::uint32_t color_space;
    std::uint32_t options[7];
};
static_assert(sizeof(PresentPlane) == 72);

// Slot 32, PresentX(count, planes, options). One SDR plane is supported.
HRESULT __stdcall queue_present(void* self, UINT count, const PresentPlane* planes, const void*) {
    if (count != 1) return E_NOTIMPL;
    if (!is_readable_cpu_range(reinterpret_cast<std::uint64_t>(planes), sizeof(PresentPlane))) return E_POINTER;
    const PresentPlane& plane = *planes;
    if (plane.count != 1 || plane.color_space != 0) return E_NOTIMPL;
    if (!is_readable_cpu_range(reinterpret_cast<std::uint64_t>(plane.resources), sizeof(void*))) return E_POINTER;
    auto* resource = static_cast<ID3D12Resource*>(plane.resources[0]);
    if (!resource) return E_POINTER;
    std::optional<RECT> rect;
    if (plane.source) {
        if (!is_readable_cpu_range(reinterpret_cast<std::uint64_t>(plane.source), sizeof(RECT))) return E_POINTER;
        rect = *plane.source;
    }
    auto& queue = com::Object<CommandQueue>::get(self).value;
    std::lock_guard guard(queue.presenter_lock);
    std::string error;
    const HRESULT hr = present::frame(queue.presenter, queue.pc.Get(), resource, rect, error);
    if (FAILED(hr)) {
        static std::once_flag logged;
        std::call_once(logged, [&] {
            const std::string text = rect ? std::format("{{{}, {}, {}, {}}}", rect->left, rect->top, rect->right,
                                                        rect->bottom)
                                          : "none";
            eprintln("D3D12: PresentX failed: {} (source rectangle {})", error, text);
        });
    }
    return hr;
}

const std::uintptr_t* queue_vtable() {
    static const std::uintptr_t* table = com::vtable<CommandQueue>(
        "ID3D12CommandQueueX", kQueueSlots,
        {{10, com::fn(&queue_execute_lists)}, {16, com::fn(&queue_signal)}, {17, com::fn(&queue_wait)},
         {18, com::fn(&queue_timestamp_frequency)}, {31, com::fn(&copy_page_mappings)}, {32, com::fn(&queue_present)}, {35, com::fn(&queue_execute_x)}});
    return table;
}

// Device slot 8, CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC*, REFIID,
// void**): rdx = a 16-byte description, r9 = the queue global (site
// 0x14247878a). Slot 48 is the Xbox-only twin used for the compute queue
// (COMPUTE, DISABLE_GPU_TIMEOUT) at site 0x142478813.
HRESULT __stdcall create_command_queue(void* self, const D3D12_COMMAND_QUEUE_DESC* desc, const void* iid, void** out) {
    if (!desc || !out) return E_POINTER;
    ID3D12Device* pc = device(self).pc.Get();
    D3D12_COMMAND_QUEUE_DESC value = *desc;
    // PC defines only DISABLE_GPU_TIMEOUT (1). GTA VI also sets 0x2 on some
    // compute queues (descriptions at 0x14615c1b0 and 0x14615c140), an
    // Xbox-only flag the PC runtime rejects.
    if (const auto xbox_only = static_cast<std::uint32_t>(value.Flags) & ~1u) {
        eprintln("D3D12: dropped Xbox queue flags 0x{:x}", xbox_only);
        value.Flags = static_cast<D3D12_COMMAND_QUEUE_FLAGS>(static_cast<std::uint32_t>(value.Flags) & 1u);
    }
    ComPtr<ID3D12CommandQueue> queue;
    const HRESULT hr = pc->CreateCommandQueue(&value, IID_PPV_ARGS(&queue));
    check_health(pc, "create_command_queue");
    if (FAILED(hr)) return hr;
    eprintln("D3D12: command queue created (type {}, priority {})", static_cast<int>(value.Type), value.Priority);
    auto* object =
        new com::Object<CommandQueue>{queue_vtable(), 1, com::read_iid(iid), "ID3D12CommandQueueX", {}};
    object->value.pc = std::move(queue);
    *out = object;
    return S_OK;
}

// ---- Frame pacing ---------------------------------------------------------------

// Interval in microseconds, scheduled event offsets, next tick per event.
struct FramePacing {
    std::uint32_t interval_us = 0;
    std::optional<std::chrono::steady_clock::time_point> epoch;
    std::uint32_t offsets[3] = {};
    std::uint64_t next_tick[3] = {};
    std::uint64_t token = 0;
};

std::mutex g_pacing_lock;
FramePacing g_pacing;

// Slot 78: (output, interval, period in intervals, flags) with a null output
// and a period of 2 or more (site 0x14247abd8): SetFrameIntervalX.
HRESULT __stdcall set_frame_interval(void*, void*, std::uint32_t interval_us, std::uint32_t period, std::uint32_t) {
    if (interval_us == 0 || period == 0) return E_INVALIDARG;
    // [Present] FrameRateLimit: N > 0 paces frame events at N fps instead of
    // the title's interval (33333 us at startup).
    if (const auto limit = config::get_int("Present", "FrameRateLimit", 0); limit > 0) {
        const auto requested = interval_us;
        interval_us = static_cast<std::uint32_t>(1'000'000 / std::min<std::int64_t>(limit, 1000));
        eprintln("D3D12: frame interval {} us overridden to {} us (FrameRateLimit {})", requested, interval_us, limit);
    }
    std::lock_guard guard(g_pacing_lock);
    g_pacing.interval_us = interval_us;
    g_pacing.epoch = std::chrono::steady_clock::now();
    std::fill(std::begin(g_pacing.next_tick), std::end(g_pacing.next_tick), 0);
    eprintln("D3D12: frame interval {} us, period {}", interval_us, period);
    return S_OK;
}

// Slot 79: (event type, offset in microseconds, flags) with type 0, the frame
// origin (site 0x14247abfc): ScheduleFrameEventX.
HRESULT __stdcall schedule_frame_event(void*, std::uint32_t kind, std::uint32_t offset_us, std::uint32_t) {
    if (kind != 0 && kind != 2) return E_INVALIDARG;
    std::lock_guard guard(g_pacing_lock);
    g_pacing.offsets[kind] = offset_us;
    eprintln("D3D12: frame event {} scheduled at +{} us", kind, offset_us);
    return S_OK;
}

// Slot 80: WaitFrameEventX at 0x142482405 and 0x142482448. Flag 2 asks for an
// origin token even when polling returns S_FALSE.
HRESULT __stdcall wait_frame_event(void*, std::uint32_t kind, std::uint32_t timeout_ms, const void* wait_list,
                                   std::uint32_t flags, std::uint64_t* token) {
    using namespace std::chrono;
    if ((kind != 0 && kind != 2) || wait_list || (flags & ~2u)) return E_INVALIDARG;
    microseconds delay;
    HRESULT status;
    std::uint64_t frame = 0;
    {
        std::lock_guard guard(g_pacing_lock);
        if (!g_pacing.epoch) return E_INVALIDARG;
        const std::uint64_t interval = g_pacing.interval_us, offset = g_pacing.offsets[kind];
        const auto elapsed = static_cast<std::uint64_t>(
            duration_cast<microseconds>(steady_clock::now() - *g_pacing.epoch).count());
        const std::uint64_t passed = (elapsed > offset ? elapsed - offset : 0) / interval;
        const std::uint64_t tick = std::max(g_pacing.next_tick[kind], passed);
        const std::uint64_t due = tick * interval + offset;
        delay = microseconds(due > elapsed ? due - elapsed : 0);
        const microseconds limit = milliseconds(timeout_ms);
        const bool ready = delay <= limit;
        if (ready) g_pacing.next_tick[kind] = tick + 1;
        if (kind == 0 && (ready || (flags & 2))) frame = ++g_pacing.token;
        delay = std::min(delay, limit);
        status = ready ? S_OK : S_FALSE;
    }
    if (delay.count() > 0) std::this_thread::sleep_for(delay);
    if (token) *token = frame;
    return status;
}

// Slot 81 (+0x288), GetFrameStatisticsX(token, kinds, count in/out, records):
// called once per frame at 0x142482710 with a token from a 4-entry ring, kinds
// 0x11100, count 6 and a stack array; the title reads records (types 0x10000
// and 0x1000) only when the call succeeds with a nonzero count (0x14248271d).
// The host keeps no display statistics yet, so it returns none. The reference
// project's device table names the slot the same way.
HRESULT __stdcall get_frame_statistics(void*, std::uint64_t, std::uint32_t, std::uint32_t* count, void*) {
    if (count) *count = 0;
    return S_OK;
}

}  // namespace

bool wait_for_queue(ID3D12CommandQueue* queue, std::string& error) {
    ComPtr<ID3D12Device> pc;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&pc))) || FAILED(pc->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        error = "could not create a completion fence";
        return false;
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) {
        error = "could not create a completion event";
        return false;
    }
    bool ok = SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event)) &&
              WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 && fence->GetCompletedValue() == 1;
    if (!ok) {
        // The driver may still signal the event; keep both alive.
        fence.Detach();
        error = "GPU completion fence timed out or the device was removed";
        return false;
    }
    CloseHandle(event);
    return true;
}

Slots queue_slots() {
    return {
        {8, com::fn(&create_command_queue)},
        {36, com::fn(&create_fence)},
        {48, com::fn(&create_command_queue)},
        {78, com::fn(&set_frame_interval)},
        {79, com::fn(&schedule_frame_event)},
        {80, com::fn(&wait_frame_event)},
        {81, com::fn(&get_frame_statistics)},
    };
}

}  // namespace xc::d3d12x
