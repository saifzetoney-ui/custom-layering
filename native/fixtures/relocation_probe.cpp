// Relocation probe: a pointer to a marker (one DIR64 fixup) and a named
// graphics import. Port of fixtures/relocation_probe.rs. The loader maps it
// and reads it; it never runs.
using Clear = unsigned int(__stdcall*)(void* context, unsigned int rgba);
extern "C" __declspec(dllimport) unsigned int __stdcall xbox_compat_clear_rgba(void* context, Clear clear,
                                                                                 unsigned int rgba);

namespace {
const char kMarker[16] = {'X', 'C', '_', 'R', 'V', 'A', '_', 'P', 'R', 'O', 'B', 'E', '_', 'v', '1', '!'};
const char* volatile g_pointer = kMarker;
void* volatile g_import = reinterpret_cast<void*>(&xbox_compat_clear_rgba);
}  // namespace

int main() {
    // Reading both keeps the fixup and the import in the executable.
    return (g_pointer != nullptr) + (g_import != nullptr);
}
