#include "core/xgameruntime.h"

#include "core/com.h"
#include "core/crash.h"
#include "core/process.h"
#include "core/text.h"

#include <windows.h>

#include <charconv>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <mutex>
#include <optional>
#include <set>

namespace xc::xgameruntime {

namespace {

constexpr std::int32_t kRegdbClassNotReg = static_cast<std::int32_t>(0x80040154);
constexpr std::int32_t kNotSufficientBuffer = static_cast<std::int32_t>(0x8007007A);  // ERROR_INSUFFICIENT_BUFFER
constexpr std::size_t kApiSlots = 8;  // unused slots are named traps

std::string text(const Guid& g) {
    return std::format("{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}", g.data1, g.data2,
                       g.data3, g.data4[0], g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6],
                       g.data4[7]);
}

__declspec(noinline) std::string callers_text() {
    // Skip the game's shared wrapper; the next frames are the stub and its caller.
    std::string from;
    for (const auto& caller : crash::callers(2, 2)) from += (from.empty() ? "" : " <- ") + caller;
    return from;
}

// ---- Persistent local storage path -------------------------------------------
//
// The stub at 0x1455e09a0 queries this API and calls slot 4 (+0x20) with
// (0x100, 256-byte char buffer, null) from 0x1428cb05a, then formats
// "%ssettings/" with the result (0x1422367c9): HRESULT (size_t size, char*
// path, size_t* used) returning a writable root with a trailing separator,
// the shape of XPersistentLocalStorageGetPath. The host serves
// game-run\PersistentLocalStorage\, outside the install folder.
constexpr Guid kPersistentLocalStoragePath = {0xf4faf4d4, 0x2d04, 0x4fce, {0xb3, 0xe0, 0x47, 0x4a, 0x71, 0x3a, 0x3e, 0x84}};

struct Empty {};

const std::optional<std::string>& persistent_local_storage_root() {
    static const std::optional<std::string> root = []() -> std::optional<std::string> {
        const auto run_dir = process::run_dir();
        if (!run_dir) return std::nullopt;
        const auto path = *run_dir / L"PersistentLocalStorage";
        std::error_code error;
        std::filesystem::create_directories(path, error);
        if (error) return std::nullopt;
        eprintln("XGameRuntime: persistent local storage at {}", narrow(path.wstring()));
        std::string narrow_path;
        for (wchar_t c : path.wstring()) {
            if (c >= 0x80) return std::nullopt;  // the API returns a narrow path
            narrow_path.push_back(static_cast<char>(c));
        }
        return narrow_path + '\\';
    }();
    return root;
}

std::int32_t __stdcall persistent_local_storage_path(void*, std::size_t size, char* path, std::size_t* used) {
    const auto& root = persistent_local_storage_root();
    if (!root) return com::from_win32(ERROR_PATH_NOT_FOUND);
    const std::size_t needed = root->size() + 1;
    if (used) *used = needed;
    if (!path || size < needed) return kNotSufficientBuffer;
    std::memcpy(path, root->c_str(), needed);
    return S_OK;
}

void* persistent_local_storage_object() {
    static const std::uintptr_t* table =
        com::vtable<Empty>("XPersistentLocalStorage", kApiSlots, {{4, com::fn(&persistent_local_storage_path)}});
    return com::Object<Empty>::create(table);
}

// Copies a NUL-terminated string into the caller's buffer (size, buffer, used).
HRESULT put_string(std::string_view text, std::size_t size, char* buffer, std::size_t* used) {
    const std::size_t needed = text.size() + 1;
    if (used) *used = needed;
    if (!buffer || size < needed) return kNotSufficientBuffer;
    std::memcpy(buffer, text.data(), text.size());
    buffer[text.size()] = 0;
    return S_OK;
}

// ---- Title (XGameGetXboxTitleId) ------------------------------------------------
//
// Provider {973a344e-24bf-4d0f-8457-56c534892b29}, asked for with iid
// 2549f142-6419-4a06-97b5-931aab7c2f34 through the stub 0x1455dd29e (from
// 0x143dda572 and 0x14222952f). Slot 3 (+0x18) is XGameGetXboxTitleId(UINT32*).
// The id is the title's own, read from MicrosoftGame.Config in its install
// folder (<TitleId>7952987A</TitleId> for GTA VI). Leaving this refused left a
// table the title fills from it empty, and its lookup at 0x140f1f330 stops the
// title (the int3 run at 0x140f1f4d5). Slot layout as in the reference
// project's XGame module.
constexpr Guid kTitleProvider = {0x973a344e, 0x24bf, 0x4d0f, {0x84, 0x57, 0x56, 0xc5, 0x34, 0x89, 0x2b, 0x29}};

std::optional<std::uint32_t> manifest_title_id() {
    static const std::optional<std::uint32_t> id = []() -> std::optional<std::uint32_t> {
        const auto folder = process::game_folder();
        if (!folder) return std::nullopt;
        std::ifstream in(std::filesystem::path(*folder) / L"MicrosoftGame.Config");
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto open = text.find("<TitleId>");
        if (open == std::string::npos) return std::nullopt;
        const auto start = open + 9, close = text.find("</TitleId>", start);
        if (close == std::string::npos) return std::nullopt;
        std::uint32_t value = 0;
        const auto [end, error] = std::from_chars(text.data() + start, text.data() + close, value, 16);
        if (error != std::errc{} || end != text.data() + close) return std::nullopt;
        eprintln("XGameRuntime: title id {:08X} (MicrosoftGame.Config)", value);
        return value;
    }();
    return id;
}

HRESULT __stdcall title_id(void*, std::uint32_t* out) {
    if (!out) return E_POINTER;
    const auto id = manifest_title_id();
    if (!id) return E_FAIL;
    *out = *id;
    return S_OK;
}

void* title_object() {
    static const std::uintptr_t* table = com::vtable<Empty>("XGameTitle", kApiSlots, {{3, com::fn(&title_id)}});
    return com::Object<Empty>::create(table);
}

// ---- System (XSystemGetConsoleId and friends) -------------------------------------
//
// Provider {e349bd1a-fc20-4e40-b99c-4178cc6b409f}, asked for with iid
// 1861cf2e-e18b-4834-a9f5-b4a4e6efb4cf through the stub 0x1455deb3b (from
// 0x143dda59c and 0x1422297f2). Slots 3-5 (+0x18/+0x20/+0x28): console id,
// sandbox id and device id, each (size, char* buffer, size_t* used). Fixed
// offline values: a zero console id of the console's 38 characters, the
// RETAIL sandbox, and a 32-byte device id in base64 (44 characters).
constexpr Guid kSystemProvider = {0xe349bd1a, 0xfc20, 0x4e40, {0xb9, 0x9c, 0x41, 0x78, 0xcc, 0x6b, 0x40, 0x9f}};

HRESULT __stdcall console_id(void*, std::size_t size, char* buffer, std::size_t* used) {
    return put_string("00000000000000000000000000000000000000", size, buffer, used);
}
HRESULT __stdcall sandbox_id(void*, std::size_t size, char* buffer, std::size_t* used) {
    return put_string("RETAIL", size, buffer, used);
}
HRESULT __stdcall device_id(void*, std::size_t size, char* buffer, std::size_t* used) {
    return put_string("eGJveC1jb21wYXQgb2ZmbGluZSBkZXZpY2UgaWQgMDE=", size, buffer, used);
}

void* system_object() {
    static const std::uintptr_t* table = com::vtable<Empty>(
        "XSystem", kApiSlots, {{3, com::fn(&console_id)}, {4, com::fn(&sandbox_id)}, {5, com::fn(&device_id)}});
    return com::Object<Empty>::create(table);
}

// IXNetworkingImpl2::GetConnectivityHint (slot 15, caller 0x1455e0e78).
// https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/networking/xnetworking/structs/xnetworkingconnectivityhint
constexpr Guid kNetworkingProvider = {0x37e56907, 0x2f10, 0x41e8, {0xb7, 0x2f, 0x36, 0xed, 0xb1, 0x85, 0x33, 0x1a}};
constexpr Guid kNetworkingInterface = {0xbf2346b2, 0x39af, 0x4658, {0xb5, 0xea, 0x44, 0x71, 0x3c, 0x7e, 0x83, 0xb3}};

struct ConnectivityHint {
    std::uint32_t level, cost, interface_type;
    bool initialized, approaching_limit, over_limit, roaming;
};
static_assert(sizeof(ConnectivityHint) == 16);

HRESULT __stdcall offline_connectivity(void*, ConnectivityHint* hint) {
    if (!hint) return E_POINTER;
    constexpr std::uint32_t none = 1;
    *hint = {none, 0, 0, true, false, false, false};
    static std::once_flag logged;
    std::call_once(logged, [] { eprintln("XGameRuntime: supplied an offline networking connectivity hint"); });
    return S_OK;
}

void* networking_object() {
    static const std::uintptr_t* table = com::vtable<Empty>(
        "IXNetworkingImpl2", 21, {{15, com::fn(&offline_connectivity)}});
    return com::Object<Empty>::create_for(table, "IXNetworkingImpl2", com::read_iid(&kNetworkingInterface));
}

// IXDisplayImpl::TryEnableHdrMode, slot 4 (caller 0x1455dce51).
// https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xdisplay/enums/xdisplayhdrmoderesult
constexpr Guid kDisplayProvider = {0x03f0fe74, 0xfdd9, 0x4e5c, {0xb6, 0x30, 0xf9, 0x33, 0x9c, 0x47, 0xac, 0xc5}};
constexpr Guid kDisplayInterface = {0x35f07670, 0x706e, 0x4bfb, {0x94, 0x76, 0x09, 0x07, 0x98, 0xc5, 0xeb, 0xf3}};

std::uint32_t __stdcall try_enable_hdr(void*, std::uint32_t, void*) {
    // PresentX uses an SDR swap chain. HDR metadata is defined only for Enabled.
    constexpr std::uint32_t disabled = 2;
    return disabled;
}

void* display_object() {
    static const std::uintptr_t* table = com::vtable<Empty>("IXDisplayImpl", 5, {{4, com::fn(&try_enable_hdr)}});
    return com::Object<Empty>::create_for(table, "IXDisplayImpl", com::read_iid(&kDisplayInterface));
}

struct Api {
    Guid guid;
    void* (*create)();
};
constexpr Api kApis[] = {
    {kPersistentLocalStoragePath, &persistent_local_storage_object},
    {kTitleProvider, &title_object},
    {kSystemProvider, &system_object},
};

std::mutex g_missing_lock;
std::set<Guid> g_missing;

}  // namespace

}  // namespace xc::xgameruntime

using xc::xgameruntime::Guid;

// HRESULT QueryApiImpl(const GUID* api, const GUID* iid, void** object): the
// stubs pass the same GUID twice (site 0x1455dca78).
extern "C" std::int32_t __stdcall QueryApiImpl(const Guid* api, const Guid* iid, void** object) {
    using namespace xc::xgameruntime;
    if (!api || !object) return xc::com::kPointer;
    *object = nullptr;
    const Guid requested = *api, interface_id = iid ? *iid : *api;
    if (requested == kNetworkingProvider) {
        if (interface_id != kNetworkingInterface) return E_NOINTERFACE;
        *object = networking_object();
        return S_OK;
    }
    if (requested == kDisplayProvider) {
        if (interface_id != kDisplayInterface) return E_NOINTERFACE;
        *object = display_object();
        return S_OK;
    }
    for (const Api& known : kApis) {
        if (known.guid == requested) {
            *object = known.create();
            return S_OK;
        }
    }
    bool first;
    {
        std::lock_guard guard(g_missing_lock);
        first = g_missing.insert(requested).second;
    }
    if (first) {
        const std::string iid_text = interface_id == requested ? "" : std::format(" (iid {})", text(interface_id));
        xc::eprintln("XGameRuntime: API {{{}}}{} not implemented; called from {}", text(requested), iid_text,
                     callers_text());
    }
    return kRegdbClassNotReg;
}

// Version handshake. GTA VI calls the Ex2 form with two packed version
// words, flags and an options pointer (site 0x1455e2cc5); failure is fatal
// to its startup. The host accepts every version.
extern "C" std::int32_t __stdcall InitializeApiImplEx2(std::uint64_t version, std::uint64_t config,
                                                       std::uint64_t flags, const void*) {
    xc::eprintln("XGameRuntime: initialized (version 0x{:x}, config 0x{:x}, flags 0x{:x})", version, config, flags);
    return S_OK;
}

// Older handshake forms, for runtimes the game would fall back to.
extern "C" std::int32_t __stdcall InitializeApiImplEx(std::uint64_t version, std::uint64_t config,
                                                      std::uint64_t flags) {
    return InitializeApiImplEx2(version, config, flags, nullptr);
}

extern "C" std::int32_t __stdcall InitializeApiImpl(std::uint64_t version, std::uint64_t config) {
    return InitializeApiImplEx2(version, config, 0, nullptr);
}

extern "C" void __stdcall UninitializeApiImpl() {}

// XErrorReport(HRESULT, const char* message): the runtime's error log.
extern "C" void __stdcall XErrorReport(std::int32_t result, const char* message) {
    xc::eprintln("XGameRuntime: error 0x{:08x}: {} (from {})", static_cast<std::uint32_t>(result),
                 message ? message : "", xc::xgameruntime::callers_text());
}
