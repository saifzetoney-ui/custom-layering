// Ports of the src/xgameruntime.rs and src/dstorage.rs tests.
#include "core/com.h"
#include "core/dstorage.h"
#include "core/loader.h"
#include "core/xgameruntime.h"
#include "test.h"

#include <windows.h>

#include <string_view>

using namespace xc;

TEST(refuses_unknown_apis_and_formats_guids) {
    const xgameruntime::Guid guid{0x12345678, 0x9abc, 0xdef0, {1, 2, 3, 4, 5, 6, 7, 8}};
    com::Iid bytes;
    std::memcpy(bytes.data(), &guid, 16);
    CHECK_EQ(com::guid_text(bytes), std::string("12345678-9abc-def0-0102-030405060708"));
    void* object = reinterpret_cast<void*>(1);
    CHECK_EQ(QueryApiImpl(&guid, &guid, &object), static_cast<std::int32_t>(0x80040154));
    CHECK(object == nullptr);
    CHECK_EQ(QueryApiImpl(&guid, &guid, nullptr), com::kPointer);
}

TEST(reports_an_initialized_offline_network_to_the_title) {
    const xgameruntime::Guid api{0x37e56907, 0x2f10, 0x41e8, {0xb7, 0x2f, 0x36, 0xed, 0xb1, 0x85, 0x33, 0x1a}};
    const xgameruntime::Guid iid{0xbf2346b2, 0x39af, 0x4658, {0xb5, 0xea, 0x44, 0x71, 0x3c, 0x7e, 0x83, 0xb3}};
    void* network = nullptr;
    CHECK_EQ(QueryApiImpl(&api, &api, &network), static_cast<std::int32_t>(E_NOINTERFACE));
    CHECK(network == nullptr);
    CHECK_EQ(QueryApiImpl(&api, &iid, &network), com::kOk);
    CHECK(network != nullptr);
    const auto hint = com::method<HRESULT(__stdcall*)(void*, void*)>(network, 15);
    CHECK_EQ(hint(network, nullptr), E_POINTER);
    std::array<std::uint32_t, 4> answer{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    CHECK_EQ(hint(network, answer.data()), S_OK);
    CHECK_EQ(answer[0], 1u);
    CHECK_EQ(answer[1], 0u);
    CHECK_EQ(answer[2], 0u);
    CHECK_EQ(answer[3], 1u);
    CHECK_EQ(com::method<std::uint32_t(__stdcall*)(void*)>(network, 2)(network), 0u);
}

TEST(reports_sdr_mode_to_the_title) {
    const xgameruntime::Guid api{0x03f0fe74, 0xfdd9, 0x4e5c, {0xb6, 0x30, 0xf9, 0x33, 0x9c, 0x47, 0xac, 0xc5}};
    const xgameruntime::Guid iid{0x35f07670, 0x706e, 0x4bfb, {0x94, 0x76, 0x09, 0x07, 0x98, 0xc5, 0xeb, 0xf3}};
    void* display = nullptr;
    CHECK_EQ(QueryApiImpl(&api, &iid, &display), com::kOk);
    CHECK(display != nullptr);
    const auto enable_hdr = com::method<std::uint32_t(__stdcall*)(void*, std::uint32_t, void*)>(display, 4);
    CHECK_EQ(enable_hdr(display, 0, nullptr), 2u);
    CHECK_EQ(com::method<std::uint32_t(__stdcall*)(void*)>(display, 2)(display), 0u);
}

TEST(opens_files_through_the_factory_and_reports_missing_ones) {
    using OpenFile = std::int32_t(__stdcall*)(void*, const wchar_t*, const void*, void**);
    using Release = std::uint32_t(__stdcall*)(void*);
    void* factory = nullptr;
    CHECK_EQ(dstorage::get_factory(nullptr, &factory), com::kOk);
    const auto open = com::method<OpenFile>(factory, 4);
    const std::wstring path = loader::probe_path(L"xbox_compat_tests.exe").wstring();
    void* file = nullptr;
    CHECK_EQ(open(factory, path.c_str(), nullptr, &file), com::kOk);
    CHECK(file != nullptr);
    CHECK_EQ(com::method<Release>(file, 2)(file), 0u);

    CHECK(open(factory, L"Z:\\no\\such\\file", nullptr, &file) < 0);
    CHECK(file == nullptr);
    com::method<Release>(factory, 2)(factory);
}

TEST(inflates_zlib_streams) {
    // Fixed Huffman with a back-reference: "hello hello hello!".
    const std::uint8_t fixed[] = {0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8,
                                  0x40, 0x90, 0x8a, 0x00, 0x40, 0xcc, 0x06, 0x9e};
    std::uint8_t out[18];
    auto result = dstorage::zlib_decompress(fixed, out);
    CHECK(!result.error && result.written == 18);
    CHECK(std::string_view(reinterpret_cast<char*>(out), 18) == "hello hello hello!");

    // Dynamic Huffman.
    const std::uint8_t dynamic[] = {0x78, 0x9c, 0x73, 0x0f, 0x71, 0x54, 0x08, 0xf3, 0x54, 0x70, 0xc9, 0x2c, 0x4a, 0x4d,
                                    0x2e, 0x09, 0x2e, 0xc9, 0x2f, 0x4a, 0x4c, 0x4f, 0x55, 0x48, 0xa9, 0xcc, 0x4b, 0xcc,
                                    0xcd, 0x4c, 0x56, 0xc8, 0x28, 0x4d, 0x4b, 0xcb, 0x4d, 0xcc, 0x53, 0x28, 0x49, 0x2d,
                                    0x2e, 0x51, 0x54, 0x70, 0x1f, 0x55, 0x4a, 0xbc, 0x52, 0x00, 0x25, 0x67, 0x78, 0xb1};
    std::vector<std::uint8_t> big(344);
    result = dstorage::zlib_decompress(dynamic, big);
    CHECK(!result.error && result.written == 344);
    std::string expected;
    for (int i = 0; i < 8; ++i) expected += "GTA VI DirectStorage dynamic huffman test! ";
    CHECK(std::string(big.begin(), big.end()) == expected);

    // Stored block.
    const std::uint8_t stored[] = {0x78, 0x01, 0x01, 0x04, 0x00, 0xfb, 0xff, 't', 'e', 's', 't', 0, 0, 0, 0};
    std::uint8_t stored_out[4];
    result = dstorage::zlib_decompress(stored, stored_out);
    CHECK(!result.error && result.written == 4);
    CHECK(std::string_view(reinterpret_cast<char*>(stored_out), 4) == "test");

    // Corrupt header.
    const std::uint8_t bad[] = {0x78, 0x9d, 0};
    CHECK(dstorage::zlib_decompress(bad, out).error != nullptr);
}

TEST(submits_file_requests_and_completes_statuses) {
    using OpenFile = std::int32_t(__stdcall*)(void*, const wchar_t*, const void*, void**);
    using CreateStatusArray = std::int32_t(__stdcall*)(void*, std::uint32_t, const char*, const void*, void**);
    using CreateQueue = std::int32_t(__stdcall*)(void*, const std::uint8_t*, const void*, void**);
    using Enqueue = void(__stdcall*)(void*, const std::uint8_t*);
    using EnqueueStatus = void(__stdcall*)(void*, void*, std::uint32_t);
    using Submit = void(__stdcall*)(void*);
    using IsComplete = std::uint8_t(__stdcall*)(void*, std::uint32_t);
    using Release = std::uint32_t(__stdcall*)(void*);

    void* factory = nullptr;
    dstorage::get_factory(nullptr, &factory);
    const std::wstring path = loader::probe_path(L"xbox_compat_tests.exe").wstring();
    void *file = nullptr, *status = nullptr, *queue = nullptr;
    CHECK_EQ(com::method<OpenFile>(factory, 4)(factory, path.c_str(), nullptr, &file), com::kOk);
    CHECK_EQ(com::method<CreateStatusArray>(factory, 5)(factory, 2, "test", nullptr, &status), com::kOk);
    std::uint8_t desc[0x20] = {};
    desc[8] = 4;
    CHECK_EQ(com::method<CreateQueue>(factory, 10)(factory, desc, nullptr, &queue), com::kOk);

    // Read the first two bytes of this executable ("MZ") from a file source.
    std::uint8_t dest[2] = {};
    std::uint8_t request[0x48] = {};
    const auto dest_ptr = reinterpret_cast<std::uint64_t>(dest);
    const auto source = reinterpret_cast<std::uint64_t>(file);
    const std::uint32_t size = 2;
    std::memcpy(request + 0x08, &dest_ptr, 8);
    std::memcpy(request + 0x18, &size, 4);
    std::memcpy(request + 0x20, &source, 8);
    std::memcpy(request + 0x30, &size, 4);
    com::method<Enqueue>(queue, 3)(queue, request);
    com::method<EnqueueStatus>(queue, 4)(queue, status, 1);
    CHECK_EQ(com::method<IsComplete>(status, 3)(status, 1), std::uint8_t{0});
    com::method<Submit>(queue, 6)(queue);
    CHECK_EQ(com::method<IsComplete>(status, 3)(status, 1), std::uint8_t{1});
    CHECK(dest[0] == 'M' && dest[1] == 'Z');

    // The queue released its references: one each is left for the test.
    CHECK_EQ(com::method<Release>(file, 2)(file), 0u);
    CHECK_EQ(com::method<Release>(status, 2)(status), 0u);
    CHECK_EQ(com::method<Release>(queue, 2)(queue), 0u);
    com::method<Release>(factory, 2)(factory);
}

#include "core/bink.h"

TEST(bink_reports_video_unavailable_and_accepts_null_movies) {
    const auto hosts = xc::bink::imports();
    CHECK_EQ(hosts.size(), std::size_t{23});
    const auto find = [&](const char* name) {
        for (const auto& host : hosts)
            if (std::string_view(host.name) == name) return host.address;
        throw std::runtime_error(name);
    };
    using Open = void*(__stdcall*)(const char*, const void*, std::uint32_t);
    using Start = std::int32_t(__stdcall*)(std::int32_t, void*);
    using Movie = std::uintptr_t(__stdcall*)(void*, std::uintptr_t, std::uintptr_t, std::uintptr_t);
    CHECK(reinterpret_cast<Open>(find("BinkOpenWithOptions"))("movies/intro.bk2", nullptr, 0) == nullptr);
    CHECK_EQ(reinterpret_cast<Start>(find("BinkStartAsyncThread"))(0, nullptr), 0);
    CHECK_EQ(reinterpret_cast<Movie>(find("BinkPause"))(nullptr, 1, 0, 0), std::uintptr_t{0});
}

#include "core/apu.h"

namespace {
template <class F>
F apu_export(const char* name) {
    for (const auto& host : xc::apu::imports())
        if (std::string_view(host.name) == name) return reinterpret_cast<F>(host.address);
    throw std::runtime_error(name);
}
}  // namespace

TEST(apu_heap_maps_device_addresses_both_ways) {
    using Alloc = HRESULT(__stdcall*)(void**, std::uint32_t*, std::uint32_t, std::uint32_t, std::uint32_t);
    using MapApu = void*(__stdcall*)(std::uint32_t);
    using MapVirtual = std::uint32_t(__stdcall*)(const void*);
    using Valid = bool(__stdcall*)(const void*, std::uint32_t);
    using Free = void(__stdcall*)(void*);
    void* block = nullptr;
    std::uint32_t apu = 0;
    CHECK_EQ(apu_export<Alloc>("ApuAlloc")(&block, &apu, 0x1000, 0x100, 1), S_OK);
    CHECK(block && apu >= 0x10000 && apu % 0x100 == 0);
    CHECK(apu_export<MapApu>("ApuMapApuAddress")(apu + 0x10) == static_cast<std::uint8_t*>(block) + 0x10);
    CHECK_EQ(apu_export<MapVirtual>("ApuMapVirtualAddress")(static_cast<std::uint8_t*>(block) + 0x20), apu + 0x20);
    CHECK(apu_export<Valid>("ApuIsVirtualAddressValid")(block, 0x100));
    CHECK(!apu_export<Valid>("ApuIsVirtualAddressValid")(&apu, 0));
    CHECK_EQ(apu_export<Alloc>("ApuAlloc")(&block, &apu, 0x100, 6, 1), E_INVALIDARG);  // align not a power of two
    apu_export<Free>("ApuFree")(apu_export<MapApu>("ApuMapApuAddress")(apu));
    CHECK(apu_export<MapApu>("ApuMapApuAddress")(apu) == nullptr);
}

TEST(coprocessor_acknowledges_commands_and_sets_notifications) {
    using Create = HRESULT(__stdcall*)(void**);
    using Alloc = HRESULT(__stdcall*)(void**, std::uint32_t*, std::uint32_t, std::uint32_t, std::uint32_t);
    void* acp = nullptr;
    CHECK_EQ(apu_export<Create>("AcpHalCreate")(&acp), S_OK);
    const auto* vtable = *static_cast<const std::uintptr_t* const*>(acp);
    using Connect = HRESULT(__stdcall*)(void*, std::uint32_t, std::uint32_t);
    using Submit = HRESULT(__stdcall*)(void*, std::uint32_t, std::uint64_t, std::uint32_t, const void*, std::uint32_t);
    using Pop = bool(__stdcall*)(void*, void*);
    using Count = std::uint32_t(__stdcall*)(void*);
    using ReleaseAcp = void(__stdcall*)(void*);
    CHECK_EQ(reinterpret_cast<Connect>(vtable[0])(acp, 0x1000, 0x1000), S_OK);
    const std::uint32_t mask = 0x10 | 0x02;  // command completed, flowgraph completed
    CHECK_EQ(reinterpret_cast<Submit>(vtable[2])(acp, 2, 0, 0, &mask, 0), S_OK);
    void* word = nullptr;
    std::uint32_t word_apu = 0;
    CHECK_EQ(apu_export<Alloc>("ApuAlloc")(&word, &word_apu, 4, 4, 2), S_OK);
    CHECK_EQ(reinterpret_cast<Submit>(vtable[2])(acp, 9, 0x1234, 0, nullptr, word_apu), S_OK);
    CHECK_EQ(*static_cast<std::uint32_t*>(word), 1u);
    CHECK_EQ(reinterpret_cast<Count>(vtable[4])(acp), 1u);
    std::uint8_t message[28] = {};
    CHECK(reinterpret_cast<Pop>(vtable[3])(acp, message));
    std::uint32_t kind, command;
    std::uint64_t id;
    std::memcpy(&kind, message, 4);
    std::memcpy(&command, message + 12, 4);
    std::memcpy(&id, message + 16, 8);
    CHECK(kind == 0x10 && command == 9 && id == 0x1234);
    CHECK(!reinterpret_cast<Pop>(vtable[3])(acp, message));
    reinterpret_cast<ReleaseAcp>(vtable[5])(acp);
}

TEST(xapu_returns_silence_sized_by_the_opus_packet) {
    // TOC 0xfc: config 31 (CELT 20 ms = 960 samples), code 0 (one frame).
    const std::uint8_t packet[] = {0xfc, 0xff, 0xfe};
    CHECK_EQ(xc::apu::opus_packet_frames(packet), 960u);
    const std::uint8_t three_frames[] = {0x0b, 0x03};  // config 1 (SILK 20 ms), code 3, 3 frames
    CHECK_EQ(xc::apu::opus_packet_frames(three_frames), 2880u);

    struct Input { std::uint32_t process, streams, per_stream, memory, frames, options; } input{1, 2, 4, 0x1000, 0, 0};
    struct Output { void* memory; HANDLE event; } output{};
    void* connection = nullptr;
    using Connect = HRESULT(__stdcall*)(const void*, void*, void**);
    CHECK_EQ(apu_export<Connect>("XApuConnect")(&input, &output, &connection), S_OK);
    CHECK(output.memory != nullptr);
#pragma pack(push, 1)
    struct Id { std::uint32_t kind, stream, sequence, options; std::uint64_t context; };
    struct Activate { Id id; std::uint32_t channels, init_length; const void* init; float pitch; std::uint32_t length; void* processing; };
    struct Process { Id id; float ramp, target; std::uint32_t first, count, input_length; const std::uint8_t* input; std::uint32_t output_length; std::uint8_t* output; };
#pragma pack(pop)
    using Enqueue = HRESULT(__stdcall*)(void*, const void*, std::uint32_t*);
    using Dequeue = HRESULT(__stdcall*)(void*, void*);
    const Activate activate{{1, 0, 0, 0, 0}, 2, 0, nullptr, 1.0f, 0, nullptr};
    CHECK_EQ(apu_export<Enqueue>("XApuEnqueueCommand")(connection, &activate, nullptr), S_OK);
    std::vector<std::uint8_t> pcm(960 * 2 * 4, 0xaa);
    const Process process{{3, 0, 1, 0, 0}, 0, 1.0f, 0, 5760, sizeof packet, packet, static_cast<std::uint32_t>(pcm.size()), pcm.data()};
    std::uint32_t total = 0;
    CHECK_EQ(apu_export<Enqueue>("XApuEnqueueCommand")(connection, &process, &total), S_OK);
    CHECK_EQ(total, 2u);
    std::uint8_t result[80];
    CHECK_EQ(apu_export<Dequeue>("XApuDequeueResult")(connection, result), S_OK);  // activate
    CHECK_EQ(apu_export<Dequeue>("XApuDequeueResult")(connection, result), S_OK);  // process
    std::uint32_t frames, bytes;
    std::memcpy(&frames, result + 48, 4);
    std::memcpy(&bytes, result + 52, 4);
    CHECK(frames == 960 && bytes == 960 * 2 * 4);
    CHECK(std::all_of(pcm.begin(), pcm.end(), [](std::uint8_t b) { return b == 0; }));
    CHECK_EQ(apu_export<Dequeue>("XApuDequeueResult")(connection, result), static_cast<HRESULT>(0x8AC81001));
    using Disconnect = HRESULT(__stdcall*)(void*);
    CHECK_EQ(apu_export<Disconnect>("XApuDisconnect")(connection), S_OK);
}

#include "core/dsp.h"

TEST(dsp_completes_commands_at_once_with_silent_output) {
    const auto find = [](const char* name) {
        for (const auto& host : xc::dsp::imports())
            if (std::string_view(host.name) == name) return host.address;
        throw std::runtime_error(name);
    };
    using Connect = HRESULT(__stdcall*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, void**);
    using Activate = HRESULT(__stdcall*)(void*, const void*, const void**, void**);
    using Submit = HRESULT(__stdcall*)(void*, const void*, std::uint32_t*);
    using One = HRESULT(__stdcall*)(void*);
    std::vector<std::uint8_t> base(0x10000);
    void* dsp = nullptr;
    CHECK_EQ(reinterpret_cast<Connect>(find("XDspConnectWithMaximumStreamLimit"))(base.data(), 0x10000, 4, 0x80, 1, &dsp), S_OK);
#pragma pack(push, 1)
    struct Desc { std::uint32_t kind, options, frames, channels, ir_floats; const float* ir; } desc{1, 0, 0x400, 1, 0, nullptr};
#pragma pack(pop)
    const void* status = nullptr;
    void* stream = nullptr;
    CHECK_EQ(reinterpret_cast<Activate>(find("XDspActivate"))(dsp, &desc, &status, &stream), S_OK);
    desc.frames = 0x300;  // not a block size the DSP takes
    void* refused = nullptr;
    CHECK_EQ(reinterpret_cast<Activate>(find("XDspActivate"))(dsp, &desc, &status, &refused), E_INVALIDARG);
    std::vector<float> input(0x400, 1.0f), output(0x400, 7.0f);
    struct Command { float gains[2]; const float* input; float* output; std::uint64_t reserved; } command{{1, 1}, input.data(), output.data(), 0};
    std::uint32_t ticket = 0;
    CHECK_EQ(reinterpret_cast<Submit>(find("XDspSubmitCommand"))(stream, &command, &ticket), S_OK);
    CHECK_EQ(ticket, 1u);
    const auto* words = static_cast<const std::uint32_t*>(status);
    CHECK(words[1] == 1 && words[3] == 0);  // completed ticket, result S_OK
    CHECK(std::all_of(output.begin(), output.end(), [](float f) { return f == 0.0f; }));
    CHECK_EQ(reinterpret_cast<One>(find("XDspDeactivate"))(stream), S_OK);
    CHECK_EQ(reinterpret_cast<One>(find("XDspDisconnect"))(dsp), S_OK);
}
