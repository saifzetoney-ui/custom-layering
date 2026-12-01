// Import-library donor for the entry probe. The loader binds this import to
// a host function and never loads this DLL; the body only satisfies the linker.
extern "C" __declspec(dllexport) unsigned int __stdcall xbox_compat_probe_mix(unsigned int value,
                                                                                const unsigned char*) {
    return value;
}
