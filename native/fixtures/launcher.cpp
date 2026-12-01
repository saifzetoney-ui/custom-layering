// Game-run launcher: the host executable whose TLS slot the game takes.
// Port of fixtures/launcher.rs.
//
// MSVC compiles EXE code to read TLS through slot 0 of the thread's TLS
// vector without loading _tls_index, so a game image only works if it owns
// index 0. Windows gives index 0 to the executable's own TLS, so this
// launcher carries the game's TLS: a 64 KiB template and no other TLS. The
// layer, loaded afterwards, writes the game's template over the reserve
// before any game thread starts and points the game's _tls_index at 0. The
// TLS callback forwards thread attach and detach to the layer.
//
// Paths come from XBOX_COMPAT_LAYER, XBOX_COMPAT_GAME, XBOX_COMPAT_RUN_DIR.
#include "tls_directory.h"

#include <windows.h>

namespace {

constexpr unsigned long kReserve = 64 * 1024;
constexpr DWORD kPath = 1024;
constexpr UINT kFailed = 0xC0DE0100;

using Notify = void(__stdcall*)(void* context, unsigned long reason);
using SetNotify = void(__stdcall*)(void* notify, void* context);

// Shared with xc::tls::SlotZero.
struct SlotZero {
    unsigned int index;
    size_t reserve;
    unsigned char* template_bytes;
    SetNotify set_notify;
};

using Launch = UINT(__stdcall*)(const SlotZero*, const wchar_t*, const wchar_t*);

void* volatile g_notify;
void* volatile g_context;

void __stdcall set_notify(void* notify, void* context) {
    InterlockedExchangePointer(const_cast<void**>(&g_notify), nullptr);
    InterlockedExchangePointer(const_cast<void**>(&g_context), context);
    InterlockedExchangePointer(const_cast<void**>(&g_notify), notify);
}

void __stdcall on_tls(void*, unsigned long reason, void*) {
    void* notify = InterlockedCompareExchangePointer(const_cast<void**>(&g_notify), nullptr, nullptr);
    if (notify) reinterpret_cast<Notify>(notify)(g_context, reason);
}

[[noreturn]] void fail(const char* message, UINT code) {
    DWORD written = 0, len = 0;
    while (message[len]) ++len;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), message, len, &written, nullptr);
    ExitProcess(code);
}

// Statics, not locals: a large frame would need __chkstk.
wchar_t g_layer[kPath], g_game[kPath], g_run_dir[kPath];

void variable(const wchar_t* name, wchar_t* buffer, const char* missing) {
    const DWORD len = GetEnvironmentVariableW(name, buffer, kPath);
    if (len == 0 || len >= kPath) fail(missing, kFailed + 1);
}

}  // namespace

extern "C" {
__declspec(allocate(".tls$B")) unsigned char g_template[kReserve];
unsigned long _tls_index = 0;
const XcTlsCallback g_callbacks[2] = {on_tls, nullptr};
extern const XcTlsDirectory _tls_used;
__declspec(allocate(".rdata$T")) const XcTlsDirectory _tls_used = {
    g_template, g_template + kReserve, &_tls_index, g_callbacks, 0, 0};

UINT __stdcall xbox_compat_launcher_main() {
    variable(L"XBOX_COMPAT_LAYER", g_layer, "Launcher: XBOX_COMPAT_LAYER is not set\n");
    variable(L"XBOX_COMPAT_GAME", g_game, "Launcher: XBOX_COMPAT_GAME is not set\n");
    variable(L"XBOX_COMPAT_RUN_DIR", g_run_dir, "Launcher: XBOX_COMPAT_RUN_DIR is not set\n");
    if (_tls_index != 0) fail("Launcher: Windows did not give the launcher TLS index 0\n", kFailed + 4);
    SlotZero slot_zero{0, kReserve, g_template, set_notify};

    HMODULE layer = LoadLibraryW(g_layer);
    if (!layer) fail("Launcher: the layer DLL did not load\n", kFailed + 5);
    FARPROC launch = GetProcAddress(layer, "xbox_compat_launch");
    if (!launch) fail("Launcher: the layer DLL has no xbox_compat_launch export\n", kFailed + 6);
    ExitProcess(reinterpret_cast<Launch>(launch)(&slot_zero, g_game, g_run_dir));
}
}
