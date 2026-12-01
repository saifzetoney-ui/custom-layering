#include "core/apu.h"

#include "core/com.h"
#include "core/config.h"
#include "core/text.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>

namespace xc::apu {

namespace {

constexpr const char* kAcpHal = "AcpHal.dll";
constexpr const char* kXapu = "xapu.dll";

void announce_muted() {
    static std::once_flag once;
    std::call_once(once, [] {
        eprintln("Audio: APU emulated; output muted (XMA/Opus decoding and mixing not built)");
    });
}

// ---- APU heap ---------------------------------------------------------------------

constexpr std::uint32_t kApuBase = 0x0001'0000;  // device addresses above 0, which means none

struct Block {
    std::size_t size, alloc_size;
    std::uint32_t apu;
    bool non_cached;
};

struct Heap {
    std::mutex lock;
    std::map<std::uintptr_t, Block> blocks;     // host address -> block
    std::map<std::uint32_t, std::uintptr_t> by_apu;  // device address -> host address
    std::map<std::uint32_t, std::uint32_t> free;     // free device ranges: start -> end
    bool created = false;
    std::uint32_t sizes[2] = {};

    void ensure_space() {
        if (!created && free.empty()) free.emplace(kApuBase, 0xffff'ffffu);
        created = true;
    }
    // First fit in the free device ranges.
    std::optional<std::uint32_t> take(std::uint32_t size, std::uint32_t align) {
        ensure_space();
        for (auto it = free.begin(); it != free.end(); ++it) {
            const std::uint64_t start = it->first, end = it->second;
            const std::uint64_t apu = (start + align - 1) / align * align;
            if (apu + size > end) continue;
            free.erase(it);
            if (start < apu) free.emplace(static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(apu));
            if (apu + size < end) free.emplace(static_cast<std::uint32_t>(apu + size), static_cast<std::uint32_t>(end));
            return static_cast<std::uint32_t>(apu);
        }
        return std::nullopt;
    }
    void give_back(std::uint32_t start, std::uint32_t end) {
        if (auto before = free.lower_bound(start); before != free.begin()) {
            --before;
            if (before->second == start) {
                start = before->first;
                free.erase(before);
            }
        }
        if (auto after = free.find(end); after != free.end()) {
            end = after->second;
            free.erase(after);
        }
        free.emplace(start, end);
    }
    // The device address of any byte of a block, 0 elsewhere.
    std::uint32_t map(std::uintptr_t host) {
        auto it = blocks.upper_bound(host);
        if (it == blocks.begin()) return 0;
        --it;
        if (host >= it->first + std::max<std::size_t>(it->second.size, 1)) return 0;
        return it->second.apu + static_cast<std::uint32_t>(host - it->first);
    }
    // The host address of a device address and the bytes left in its block.
    std::optional<std::pair<std::uint8_t*, std::size_t>> unmap(std::uint32_t apu) {
        auto it = by_apu.upper_bound(apu);
        if (it == by_apu.begin()) return std::nullopt;
        --it;
        const Block& block = blocks.at(it->second);
        const std::uint32_t offset = apu - it->first;
        if (offset >= std::max<std::size_t>(block.size, 1)) return std::nullopt;
        return std::pair{reinterpret_cast<std::uint8_t*>(it->second + offset), block.size - offset};
    }
};

Heap g_heap;

std::optional<std::pair<void*, std::uint32_t>> heap_alloc(std::size_t size, std::size_t align, bool non_cached) {
    align = std::max<std::size_t>(align, 16);
    const std::size_t alloc_size = (std::max<std::size_t>(size, 1) + align - 1) / align * align;
    if (alloc_size > 0xffff'0000u) return std::nullopt;
    std::lock_guard guard(g_heap.lock);
    const auto apu = g_heap.take(static_cast<std::uint32_t>(alloc_size), static_cast<std::uint32_t>(align));
    if (!apu) return std::nullopt;
    void* host = _aligned_malloc(alloc_size, align);
    if (!host) {
        g_heap.give_back(*apu, *apu + static_cast<std::uint32_t>(alloc_size));
        return std::nullopt;
    }
    std::memset(host, 0, alloc_size);
    const auto address = reinterpret_cast<std::uintptr_t>(host);
    g_heap.blocks[address] = {size, alloc_size, *apu, non_cached};
    g_heap.by_apu[*apu] = address;
    return std::pair{host, *apu};
}

void heap_free(void* host) {
    if (!host) return;
    std::lock_guard guard(g_heap.lock);
    const auto it = g_heap.blocks.find(reinterpret_cast<std::uintptr_t>(host));
    if (it == g_heap.blocks.end()) return;
    const Block block = it->second;
    g_heap.blocks.erase(it);
    g_heap.by_apu.erase(block.apu);
    g_heap.give_back(block.apu, block.apu + static_cast<std::uint32_t>(block.alloc_size));
    _aligned_free(host);
}

// HRESULT ApuCreateHeap(UINT32 cached, UINT32 non_cached): sizes the heap once.
HRESULT __stdcall apu_create_heap(std::uint32_t cached, std::uint32_t non_cached) {
    constexpr HRESULT kAlreadyAllocated = static_cast<HRESULT>(0x8ACA0001);
    if (cached == 0) return E_INVALIDARG;
    std::lock_guard guard(g_heap.lock);
    if (g_heap.created) return kAlreadyAllocated;
    g_heap.ensure_space();
    g_heap.sizes[0] = cached;
    g_heap.sizes[1] = non_cached;
    eprintln("Audio: APU heap created ({:#x} cached, {:#x} non-cached)", cached, non_cached);
    return S_OK;
}

// HRESULT ApuAlloc(void** out, UINT32* apu, UINT32 size, UINT32 align, UINT32 flags);
// flag 2 is non-cached.
HRESULT __stdcall apu_alloc(void** out, std::uint32_t* apu, std::uint32_t size, std::uint32_t align, std::uint32_t flags) {
    if (!out || size == 0 || align < 4 || (align & (align - 1))) return E_INVALIDARG;
    const auto block = heap_alloc(size, align, (flags & 2) != 0);
    if (!block) {
        eprintln("Audio: APU heap cannot give {:#x} bytes aligned {:#x}", size, align);
        return E_OUTOFMEMORY;
    }
    *out = block->first;
    if (apu) *apu = block->second;
    return S_OK;
}

void __stdcall apu_free(void* host) { heap_free(host); }

void* __stdcall apu_map_apu_address(std::uint32_t apu) {
    std::lock_guard guard(g_heap.lock);
    const auto found = g_heap.unmap(apu);
    return found ? found->first : nullptr;
}

std::uint32_t __stdcall apu_map_virtual_address(const void* host) {
    std::lock_guard guard(g_heap.lock);
    return g_heap.map(reinterpret_cast<std::uintptr_t>(host));
}

bool __stdcall apu_is_virtual_address_valid(const void* host, std::uint32_t align) {
    const std::uint32_t apu = apu_map_virtual_address(host);
    return apu != 0 && (align == 0 || apu % align == 0);
}

// ---- SHAPE contexts -----------------------------------------------------------------

// Six counts (rate conversion, EQ/compression, filter/volume, DMA, XMA, PCM),
// then the six arrays and their device addresses.
#pragma pack(push, 1)
struct ShapeContexts {
    std::uint32_t counts[6];
    void* arrays[6];
    std::uint32_t apu[6];
};
#pragma pack(pop)
static_assert(sizeof(ShapeContexts) == 96);

// Bytes per context: rate conversion, DMA and XMA as middleware clears them;
// the others a generous upper bound.
constexpr std::size_t kContextBytes[6] = {32, 256, 256, 16, 64, 256};

std::mutex g_contexts_lock;
std::optional<std::array<void*, 6>> g_contexts;

HRESULT __stdcall allocate_shape_contexts(ShapeContexts* contexts) {
    if (!contexts) return E_INVALIDARG;
    std::lock_guard guard(g_contexts_lock);
    if (g_contexts) return E_FAIL;
    std::uint32_t counts[6];
    std::memcpy(counts, contexts->counts, sizeof counts);
    std::array<void*, 6> arrays{};
    std::uint32_t addresses[6] = {};
    for (int i = 0; i < 6; ++i) {
        if (counts[i] == 0) continue;
        const auto block = heap_alloc(std::size_t{counts[i]} * kContextBytes[i], 256, false);
        if (!block) {
            for (void* p : arrays) heap_free(p);
            return E_OUTOFMEMORY;
        }
        arrays[i] = block->first;
        addresses[i] = block->second;
    }
    std::memcpy(contexts->arrays, arrays.data(), sizeof contexts->arrays);
    std::memcpy(contexts->apu, addresses, sizeof contexts->apu);
    g_contexts = arrays;
    eprintln("Audio: SHAPE contexts allocated (XMA voices {}, PCM {})", counts[4], counts[5]);
    return S_OK;
}

HRESULT __stdcall release_shape_contexts() {
    std::lock_guard guard(g_contexts_lock);
    if (!g_contexts) return E_FAIL;
    for (void* p : *g_contexts) heap_free(p);
    g_contexts.reset();
    return S_OK;
}

// ---- Audio coprocessor ----------------------------------------------------------------

constexpr std::uint32_t kLoadFlowgraph = 1, kRegisterMessages = 2, kUnregisterMessages = 3;
constexpr std::uint32_t kFlowgraphCompleted = 0x02, kCommandCompleted = 0x10, kDisconnected = 0x80;
constexpr std::uint64_t kFramesPerSecond = 375;  // audio frames of 128 samples at 48 kHz

#pragma pack(push, 1)
struct Message {
    std::uint32_t kind, dropped, usec;
    std::uint8_t data[16];
};
#pragma pack(pop)

struct AcpState {
    bool connected = false;
    std::uint32_t mask = 0;  // message kinds the title registered for
    std::deque<Message> messages;
    std::size_t capacity = 0;
    std::uint32_t dropped = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();

    std::uint64_t usec() const {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - since).count());
    }
    // Queues a registered message; a full queue drops it and counts it in the next one.
    void post(std::uint32_t kind, const void* data, std::size_t len) {
        if (!(mask & kind)) return;
        if (messages.size() >= capacity) {
            ++dropped;
            return;
        }
        Message message{kind, std::exchange(dropped, 0u), static_cast<std::uint32_t>(usec()), {}};
        std::memcpy(message.data, data, std::min(len, sizeof message.data));
        messages.push_back(message);
    }
};

struct Acp {
    const std::uintptr_t* vtable;
    std::mutex lock;
    AcpState state;
};

HRESULT __stdcall acp_connect(Acp* self, std::uint32_t commands, std::uint32_t messages) {
    if (commands == 0) return E_INVALIDARG;
    std::lock_guard guard(self->lock);
    self->state.connected = true;
    self->state.capacity = messages;
    return S_OK;
}

HRESULT __stdcall acp_disconnect(Acp* self) {
    std::lock_guard guard(self->lock);
    if (!self->state.connected) return E_FAIL;
    self->state.post(kDisconnected, nullptr, 0);
    self->state.connected = false;
    return S_OK;
}

// submit(command, id, frame, data, notification): done at once.
HRESULT __stdcall acp_submit(Acp* self, std::uint32_t command, std::uint64_t id, std::uint32_t, const void* data,
                             std::uint32_t notification) {
    static std::mutex seen_lock;
    static std::uint64_t seen = 0;
    {
        std::lock_guard guard(seen_lock);
        if (command < 64 && !(seen & (1ull << command))) {
            seen |= 1ull << command;
            eprintln("Audio: first coprocessor command {} (acknowledged{})", command,
                     command >= 5 && command <= 8 ? "; XMA voice muted" : "");
        }
    }
    const auto word = [&](std::size_t at) -> std::uint32_t {
        return data ? read32(static_cast<const std::uint8_t*>(data) + 4 * at) : 0;
    };
    std::lock_guard guard(self->lock);
    auto& state = self->state;
    switch (command) {
        case kRegisterMessages: state.mask |= word(0); break;
        case kUnregisterMessages: state.mask &= ~word(0); break;
        case kLoadFlowgraph: {
            const std::uint32_t flowgraph = word(1);
            state.post(kFlowgraphCompleted, &flowgraph, sizeof flowgraph);
            break;
        }
        default: break;  // XMA and SHAPE commands: acknowledged, not carried out (muted)
    }
    if (id != 0) {
        std::uint8_t done[16];
        const auto frame = static_cast<std::uint32_t>(state.usec() * kFramesPerSecond / 1'000'000);
        std::memcpy(done, &command, 4);
        std::memcpy(done + 4, &id, 8);
        std::memcpy(done + 12, &frame, 4);
        state.post(kCommandCompleted, done, sizeof done);
    }
    if (notification != 0) {
        std::lock_guard heap_guard(g_heap.lock);
        if (const auto target = g_heap.unmap(notification); target && target->second >= 4) {
            const std::uint32_t one = 1;
            std::memcpy(target->first, &one, 4);
        }
    }
    return S_OK;
}

bool __stdcall acp_pop_message(Acp* self, Message* out) {
    std::lock_guard guard(self->lock);
    if (self->state.messages.empty()) return false;
    if (out) std::memcpy(out, &self->state.messages.front(), sizeof(Message));
    self->state.messages.pop_front();
    return true;
}

std::uint32_t __stdcall acp_message_count(Acp* self) {
    std::lock_guard guard(self->lock);
    return static_cast<std::uint32_t>(self->state.messages.size());
}

void __stdcall acp_release(Acp* self) { delete self; }

// Not COM: connect, disconnect, submit, pop, count, release, then room for a
// newer title's methods, which are named traps.
const std::uintptr_t* acp_vtable() {
    static const std::uintptr_t* table = [] {
        auto* entries = new std::vector<std::uintptr_t>{
            com::fn(&acp_connect),   com::fn(&acp_disconnect),    com::fn(&acp_submit),
            com::fn(&acp_pop_message), com::fn(&acp_message_count), com::fn(&acp_release)};
        entries->resize(14, 0);
        com::fill_traps("IAcpHal", *entries);
        return entries->data();
    }();
    return table;
}

HRESULT __stdcall acp_hal_create(Acp** out) {
    if (!out) return E_INVALIDARG;
    announce_muted();
    auto* acp = new Acp{};
    acp->vtable = acp_vtable();
    *out = acp;
    return S_OK;
}

// ---- xapu -----------------------------------------------------------------------------

constexpr HRESULT kQueueFull = static_cast<HRESULT>(0x8AC81000);
constexpr HRESULT kPendingResults = static_cast<HRESULT>(0x8AC81001);
constexpr HRESULT kInvalidCommand = static_cast<HRESULT>(0x8AC81002);
constexpr HRESULT kInvalidStream = static_cast<HRESULT>(0x8AC81003);
constexpr HRESULT kAlreadyActive = static_cast<HRESULT>(0x8AC81005);
constexpr std::uint32_t kDecodeOpus = 1, kDecodeConvertOpus = 2, kConvertPcm = 3;
constexpr std::uint32_t kActivate = 1, kDeactivate = 2, kProcess = 3, kNotify = 4, kReset = 5;
constexpr std::uint32_t kSignal = 1, kResultEvent = 8;
constexpr std::uint32_t kMaxFrames = 5760;  // the longest Opus packet at 48 kHz (120 ms)

struct ConnectInput {
    std::uint32_t process, streams, commands_per_stream, memory, frames_per_output, options;
};
struct ConnectOutput {
    void* memory;
    HANDLE result_event;
};
#pragma pack(push, 1)
struct CommandId {
    std::uint32_t kind, stream, sequence, options;
    std::uint64_t context;
};
struct Activate {
    CommandId id;
    std::uint32_t channels, init_length;
    const void* init;
    float start_pitch;
    std::uint32_t processing_length;
    void* processing;
};
struct Process {
    CommandId id;
    float pitch_ramp, target_pitch;
    std::uint32_t first_frame, frame_count, input_length;
    const std::uint8_t* input;
    std::uint32_t output_length;
    std::uint8_t* output;
};
struct ApuResult {
    CommandId id;
    std::uint32_t state;
    std::uint64_t state_data, usec;
    HRESULT error;
    std::uint32_t frames, output_length;
    std::uint8_t* output;
    float pitch;
    std::uint32_t input_length;
    const std::uint8_t* input;
};
#pragma pack(pop)
static_assert(sizeof(CommandId) == 24 && sizeof(ApuResult) == 80);

struct Connection {
    void* memory;
    HANDLE event;
    std::uint32_t options, per_stream, process, chunk;
    std::mutex lock;
    std::vector<std::uint32_t> channels;  // 0 = inactive stream
    std::vector<std::uint32_t> queued;
    std::deque<ApuResult> results;
    std::uint32_t commands = 0, dequeued = 0;
};

HRESULT __stdcall xapu_connect(const ConnectInput* input, ConnectOutput* output, Connection** handle) {
    if (!input || !output || !handle) return E_INVALIDARG;
    if (input->streams < 1 || input->streams > 500 || input->commands_per_stream < 1 ||
        input->commands_per_stream > 16 || input->memory == 0)
        return E_INVALIDARG;
    const std::uint32_t chunk = input->frames_per_output;
    const bool chunk_ok = chunk == 256 || chunk == 480 || chunk == 512 || chunk == 960 || chunk == 1024;
    if (input->process == kDecodeOpus ? chunk != 0
        : (input->process == kDecodeConvertOpus || input->process == kConvertPcm) ? !chunk_ok
                                                                                  : true) {
        if (input->process > kConvertPcm) eprintln("Audio: unknown xapu processing kind {}", input->process);
        return input->process > kConvertPcm ? E_NOTIMPL : E_INVALIDARG;
    }
    void* memory = _aligned_malloc(input->memory, 16);
    if (!memory) return E_OUTOFMEMORY;
    std::memset(memory, 0, input->memory);
    HANDLE event = nullptr;
    if (input->options & kResultEvent) {
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) {
            _aligned_free(memory);
            return E_OUTOFMEMORY;
        }
    }
    announce_muted();
    auto* connection = new Connection{memory, event, input->options, input->commands_per_stream, input->process, chunk};
    connection->channels.assign(input->streams, 0);
    connection->queued.assign(input->streams, 0);
    eprintln("Audio: xapu connected (kind {}, {} streams, {:#x} bytes)", input->process, input->streams, input->memory);
    *output = {memory, event};
    *handle = connection;
    return S_OK;
}

HRESULT __stdcall xapu_disconnect(Connection* handle) {
    if (!handle) return E_INVALIDARG;
    if (handle->event) CloseHandle(handle->event);
    _aligned_free(handle->memory);
    delete handle;
    return S_OK;
}

// Silence of the right length for one PROCESS command.
void process_silence(const Connection& connection, std::uint32_t channels, const Process& command, ApuResult& result) {
    result.input = command.input;
    result.input_length = command.input_length;
    result.output = command.output;
    if (!command.output || (connection.process != kConvertPcm && (!command.input || command.input_length == 0))) {
        result.error = E_INVALIDARG;
        return;
    }
    std::uint32_t frames;
    if (connection.process == kDecodeOpus) {
        const std::uint32_t decoded = opus_packet_frames({command.input, command.input_length});
        const std::uint32_t first = std::min(command.first_frame, decoded);
        frames = std::min(decoded - first, command.frame_count);
    } else {
        frames = connection.chunk;
    }
    frames = std::min(frames, command.output_length / (4 * channels));
    const std::uint32_t bytes = frames * channels * 4;
    std::memset(command.output, 0, bytes);  // float PCM silence
    result.frames = frames;
    result.output_length = bytes;
}

HRESULT __stdcall xapu_enqueue_command(Connection* handle, const CommandId* command, std::uint32_t* total) {
    if (!handle || !command) return E_INVALIDARG;
    CommandId id;
    std::memcpy(&id, command, sizeof id);
    std::lock_guard guard(handle->lock);
    if (id.stream >= handle->channels.size()) return kInvalidStream;
    if (handle->queued[id.stream] >= handle->per_stream) return kQueueFull;
    ApuResult result{};
    result.id = id;
    result.pitch = 1.0f;
    auto& channels = handle->channels[id.stream];
    switch (id.kind) {
        case kActivate: {
            Activate activate;
            std::memcpy(&activate, command, sizeof activate);
            if (channels) result.error = kAlreadyActive;
            else if (activate.channels < 1 || activate.channels > 8) result.error = E_INVALIDARG;
            else channels = activate.channels;
            break;
        }
        case kDeactivate: channels = 0; break;
        case kReset:
        case kNotify: break;
        case kProcess: {
            Process process;
            std::memcpy(&process, command, sizeof process);
            if (!channels) result.error = kInvalidStream;
            else process_silence(*handle, channels, process, result);
            break;
        }
        default: return kInvalidCommand;
    }
    ++handle->queued[id.stream];
    ++handle->commands;
    handle->results.push_back(result);
    if (total) *total = handle->commands;
    if ((id.options & kSignal) && handle->event) SetEvent(handle->event);
    return S_OK;
}

HRESULT __stdcall xapu_dequeue_result(Connection* handle, ApuResult* out) {
    if (!handle || !out) return E_INVALIDARG;
    std::lock_guard guard(handle->lock);
    if (handle->results.empty()) return kPendingResults;
    const ApuResult result = handle->results.front();
    handle->results.pop_front();
    --handle->queued[result.id.stream];
    ++handle->dequeued;
    std::memcpy(out, &result, sizeof result);
    return S_OK;
}

std::uint32_t __stdcall xapu_get_result_count(Connection* handle, std::uint32_t* total) {
    if (!handle) return 0;
    std::lock_guard guard(handle->lock);
    if (total) *total = handle->dequeued;
    return static_cast<std::uint32_t>(handle->results.size());
}

}  // namespace

std::uint32_t opus_packet_frames(std::span<const std::uint8_t> packet) {
    if (packet.empty()) return 0;
    const std::uint8_t toc = packet[0];
    const std::uint32_t config = toc >> 3;
    // Samples per frame at 48 kHz: SILK 10/20/40/60 ms, hybrid 10/20 ms, CELT 2.5/5/10/20 ms.
    std::uint32_t per_frame;
    if (config < 12) per_frame = std::array<std::uint32_t, 4>{480, 960, 1920, 2880}[config % 4];
    else if (config < 16) per_frame = std::array<std::uint32_t, 2>{480, 960}[config % 2];
    else per_frame = std::array<std::uint32_t, 4>{120, 240, 480, 960}[config % 4];
    std::uint32_t count;
    switch (toc & 3) {
        case 0: count = 1; break;
        case 1:
        case 2: count = 2; break;
        default:
            if (packet.size() < 2) return 0;
            count = packet[1] & 0x3f;
            break;
    }
    const std::uint32_t frames = per_frame * count;
    return frames > kMaxFrames ? 0 : frames;
}

std::vector<HostImport> imports() {
    if (!config::get_bool("Audio", "Emulate", true)) return {};
    return {
        {kAcpHal, "ApuCreateHeap", com::fn(&apu_create_heap)},
        {kAcpHal, "ApuAlloc", com::fn(&apu_alloc)},
        {kAcpHal, "ApuFree", com::fn(&apu_free)},
        {kAcpHal, "ApuMapApuAddress", com::fn(&apu_map_apu_address)},
        {kAcpHal, "ApuMapVirtualAddress", com::fn(&apu_map_virtual_address)},
        {kAcpHal, "ApuIsVirtualAddressValid", com::fn(&apu_is_virtual_address_valid)},
        {kAcpHal, "AcpHalAllocateShapeContexts", com::fn(&allocate_shape_contexts)},
        {kAcpHal, "AcpHalReleaseShapeContexts", com::fn(&release_shape_contexts)},
        {kAcpHal, "AcpHalCreate", com::fn(&acp_hal_create)},
        {kXapu, "XApuConnect", com::fn(&xapu_connect)},
        {kXapu, "XApuDisconnect", com::fn(&xapu_disconnect)},
        {kXapu, "XApuEnqueueCommand", com::fn(&xapu_enqueue_command)},
        {kXapu, "XApuDequeueResult", com::fn(&xapu_dequeue_result)},
        {kXapu, "XApuGetResultCount", com::fn(&xapu_get_result_count)},
    };
}

}  // namespace xc::apu
