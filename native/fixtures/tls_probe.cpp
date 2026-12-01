// x64 executable with static TLS and a TLS callback, entered by the loader.
// Port of fixtures/tls_probe.rs: it reaches its block the way MSVC code
// does (gs:[0x58][_tls_index] + offset). The callback marks threads it saw
// attach and counts process attach and thread detach.
#include "tls_directory.h"

#include <intrin.h>

namespace {

constexpr unsigned int kCounterStart = 0x1000;

struct ProbeTls {
    unsigned int counter;
    unsigned int attached;
};

volatile long g_process_attaches;
volatile long g_thread_detaches;

}  // namespace

extern "C" {
__declspec(allocate(".tls$B")) ProbeTls g_template = {kCounterStart, 0};
unsigned long _tls_index = 0;
void __stdcall on_tls(void*, unsigned long reason, void*);
const XcTlsCallback g_callbacks[2] = {on_tls, nullptr};
extern const XcTlsDirectory _tls_used;
__declspec(allocate(".rdata$T")) const XcTlsDirectory _tls_used = {
    &g_template, &g_template + 1, &_tls_index, g_callbacks, 0, 0};
}

namespace {

// This thread's copy of the template, found the way compiled code finds it.
ProbeTls* this_thread() {
    auto** vector = reinterpret_cast<unsigned char**>(__readgsqword(0x58));
    const auto offset = reinterpret_cast<const unsigned char*>(&g_template) -
                        static_cast<const unsigned char*>(_tls_used.start);
    return reinterpret_cast<ProbeTls*>(vector[_tls_index] + offset);
}

}  // namespace

extern "C" {
void __stdcall on_tls(void*, unsigned long reason, void*) {
    switch (reason) {
        case 1: _InterlockedIncrement(&g_process_attaches); break;
        // Thread attach runs on the new thread after its block exists.
        case 2: static_cast<volatile ProbeTls*>(this_thread())->attached = 1; break;
        case 3: _InterlockedIncrement(&g_thread_detaches); break;
        default: break;
    }
}

// Loader contract: `unsigned(__stdcall*)(unsigned op)`. 0 increments and
// returns this thread's counter, 1 returns whether this thread saw a thread
// attach, 2 and 3 return the process-attach and thread-detach counts.
unsigned int __stdcall xbox_compat_tls_probe_entry(unsigned int op) {
    volatile ProbeTls* tls = this_thread();
    switch (op) {
        case 0: return ++tls->counter;
        case 1: return tls->attached;
        case 2: return static_cast<unsigned int>(g_process_attaches);
        case 3: return static_cast<unsigned int>(g_thread_detaches);
        default: return 0xffffffffu;
    }
}
}
