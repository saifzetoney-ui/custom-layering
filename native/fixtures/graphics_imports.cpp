// Import-library donor for the relocation probe's graphics import. The
// loader binds or traps this import and never loads this DLL.
using Clear = unsigned int(__stdcall*)(void* context, unsigned int rgba);

extern "C" __declspec(dllexport) unsigned int __stdcall xbox_compat_clear_rgba(void* context, Clear clear,
                                                                                 unsigned int rgba) {
    return clear(context, rgba);
}
