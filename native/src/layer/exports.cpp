// xbox_compat_layer.dll: the entry point the game-run launcher calls.
#include "core/loader.h"
#include "core/text.h"
#include "core/tls.h"

#include <windows.h>

#include <fcntl.h>
#include <io.h>

// Passes the launcher's own index-0 TLS. `game` and `run_dir` are
// NUL-terminated UTF-16 paths. Returns the game's exit code, or 0xC0DE02xx
// if the layer could not start it.
extern "C" std::uint32_t __stdcall xbox_compat_launch(const xc::tls::SlotZero* slot_zero,
                                                                             const wchar_t* game,
                                                                             const wchar_t* run_dir) {
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    xc::tls::offer_slot_zero(*slot_zero);
    try {
        return xc::loader::run(game, run_dir);
    } catch (const xc::Error& error) {
        xc::eprintln("Game run failed: {}", error.what());
        return 0xC0DE0200;
    } catch (const std::exception& error) {
        xc::eprintln("Game run failed: {}", error.what());
        return 0xC0DE0201;
    }
}
