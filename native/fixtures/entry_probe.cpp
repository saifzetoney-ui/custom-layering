// Minimal x64 executable entered through the project's own loader. Port of
// fixtures/entry_probe.rs: no runtime library, one named host import, so the
// loader binds every import itself and calls the entry point directly.

extern "C" __declspec(dllimport) unsigned int __stdcall xbox_compat_probe_mix(unsigned int value,
                                                                                const unsigned char* marker);

namespace {
const unsigned char kMarker[16] = {'X', 'C', '_', 'E', 'N', 'T', 'R', 'Y', '_', 'P', 'R', 'O', 'B', 'E', '1', '!'};
// The linker emits a DIR64 fixup for this pointer; the volatile read keeps
// the relocated slot in use instead of a RIP-relative address.
const unsigned char* volatile g_pointer = kMarker;
}  // namespace

// Loader contract: `unsigned(__stdcall*)(unsigned seed)`.
extern "C" unsigned int __stdcall xbox_compat_probe_entry(unsigned int seed) {
    const unsigned char* marker = g_pointer;
    const unsigned int first = xbox_compat_probe_mix(seed, marker);
    const unsigned int second = xbox_compat_probe_mix(first, marker);
    return second ^ 0x5a5a5a5au;
}
