// TLS carrier DLL for manually mapped images. Port of fixtures/tls_carrier.rs.
//
// The Windows loader gives this DLL a TLS index and keeps a per-thread block
// for it on every thread, including threads that exist when it loads. The
// host writes an image's template over `g_template` in a copy of this file,
// loads it, and points the image's _tls_index at this DLL's index. DllMain
// forwards thread attach and detach to a host callback.
#include "tls_directory.h"

#include <windows.h>

namespace {

constexpr unsigned long kReserve = 64 * 1024;

// Non-zero so the reserve stays in file-backed data the host can patch.
struct Reserve {
    unsigned char bytes[kReserve];
    constexpr Reserve() : bytes{} {
        for (unsigned long i = 0; i < kReserve; ++i) bytes[i] = 0xcc;
    }
};

using Notify = void(__stdcall*)(void* context, unsigned long reason);
void* volatile g_notify;
void* volatile g_context;

}  // namespace

extern "C" {
__declspec(allocate(".tls$B")) constinit Reserve g_template;
unsigned long _tls_index = 0;
extern const XcTlsDirectory _tls_used;
__declspec(allocate(".rdata$T")) const XcTlsDirectory _tls_used = {
    g_template.bytes, g_template.bytes + kReserve, &_tls_index, nullptr, 0, 0};

// The loader sets up TLS for a DLL only on its import-snapping path: with
// no imports the directory is ignored and _tls_index stays 0, aliasing the
// host's block. This kernel32 import keeps the carrier on that path.
__declspec(dllexport) DWORD __stdcall xbox_compat_carrier_thread() { return GetCurrentThreadId(); }

// TLS index the Windows loader assigned to this DLL.
__declspec(dllexport) unsigned int __stdcall xbox_compat_carrier_index() { return _tls_index; }

// Size of the template reserve, so the host can check its patch.
__declspec(dllexport) size_t __stdcall xbox_compat_carrier_reserve() { return kReserve; }

// Installs or clears (null `notify`) the host thread callback.
__declspec(dllexport) void __stdcall xbox_compat_carrier_set_notify(void* notify, void* context) {
    InterlockedExchangePointer(const_cast<void**>(&g_notify), nullptr);
    InterlockedExchangePointer(const_cast<void**>(&g_context), context);
    InterlockedExchangePointer(const_cast<void**>(&g_notify), notify);
}

BOOL __stdcall xbox_compat_carrier_main(HINSTANCE, DWORD reason, void*) {
    void* notify = InterlockedCompareExchangePointer(const_cast<void**>(&g_notify), nullptr, nullptr);
    if (notify) reinterpret_cast<Notify>(notify)(g_context, reason);
    return TRUE;
}
}
