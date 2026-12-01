#include "core/bink.h"

#include "core/com.h"
#include "core/config.h"
#include "core/crash.h"
#include "core/text.h"
#include "core/traps.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

namespace xc::bink {

namespace {

constexpr const char* kLibrary = "Bink2Scarlett.dll";

// A movie handle reached a movie call, but this host never issues one.
[[noreturn]] void foreign_handle(const char* call, void* movie) {
    std::string from;
    for (const auto& caller : crash::callers(0, 2)) from += (from.empty() ? "" : " <- ") + caller;
    eprintln("Bink: {} called with movie handle {:#x} the host never issued (from {})", call,
             reinterpret_cast<std::uintptr_t>(movie), from);
    traps::terminate();
}

// Accepts the four OS file callbacks (open, read, ... at 0x1415e3c1f-34);
// no movie is opened, so they are never called.
void __stdcall set_os_file_callbacks(void*, void*, void*, void*) {}

// Accepts the title's allocator pair (0x1415e3c41/48).
void __stdcall set_memory(void*, void*) {}

// S32 BinkStartAsyncThread(S32 thread, void* param): no decoding threads.
std::int32_t __stdcall start_async_thread(std::int32_t, void*) { return 0; }

// S32 BinkSetSoundSystem(open, param): no Bink sound output.
std::int32_t __stdcall set_sound_system(void*, std::uintptr_t) { return 0; }

// S32 BinkGetPlatformInfo(what, out): nothing to report.
std::int32_t __stdcall get_platform_info(std::uint32_t, void*) { return 0; }

void __stdcall free_globals() {}

// S32 BinkRequestStopAsyncThreadsMulti / BinkWaitStopAsyncThreadsMulti(threads, count).
std::int32_t __stdcall stop_async_threads(void*, std::uint32_t) { return 1; }

// HBINK BinkOpenWithOptions(name, options, flags): video unavailable.
void* __stdcall open_with_options(const char* name, const void*, std::uint32_t flags) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 4) {
        // With the file-handle flag the name is a handle, not text.
        std::string text = "(not a readable name)";
        MEMORY_BASIC_INFORMATION info{};
        if (name && VirtualQuery(name, &info, sizeof info) && info.State == MEM_COMMIT &&
            !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            const std::size_t room = reinterpret_cast<const char*>(info.BaseAddress) + info.RegionSize - name;
            const std::size_t len = strnlen(name, std::min<std::size_t>(room, 260));
            text.assign(name, len);
        }
        eprintln("Bink: movie skipped (video unavailable): {} (flags {:#x})", text, flags);
    }
    return nullptr;
}

// Movie calls: null is the only handle that can arrive; return the "no
// movie" answer for it.
std::uintptr_t __stdcall movie_call_close(void* movie) {
    if (movie) foreign_handle("BinkClose", movie);
    return 0;
}
#define XC_MOVIE_CALL(fn, name)                                                       \
    std::uintptr_t __stdcall fn(void* movie, std::uintptr_t, std::uintptr_t, std::uintptr_t) { \
        if (movie) foreign_handle(name, movie);                                       \
        return 0;                                                                     \
    }
XC_MOVIE_CALL(movie_do_frame, "BinkDoFrame")
XC_MOVIE_CALL(movie_do_frame_async_multi, "BinkDoFrameAsyncMulti")
XC_MOVIE_CALL(movie_do_frame_async_wait, "BinkDoFrameAsyncWait")
XC_MOVIE_CALL(movie_get_frame_buffers_info, "BinkGetFrameBuffersInfo")
XC_MOVIE_CALL(movie_get_key_frame, "BinkGetKeyFrame")
XC_MOVIE_CALL(movie_goto, "BinkGoto")
XC_MOVIE_CALL(movie_next_frame, "BinkNextFrame")
XC_MOVIE_CALL(movie_pause, "BinkPause")
XC_MOVIE_CALL(movie_register_frame_buffers, "BinkRegisterFrameBuffers")
XC_MOVIE_CALL(movie_set_volume, "BinkSetVolume")
XC_MOVIE_CALL(movie_set_will_loop, "BinkSetWillLoop")
XC_MOVIE_CALL(movie_should_skip, "BinkShouldSkip")
XC_MOVIE_CALL(movie_wait, "BinkWait")
#undef XC_MOVIE_CALL

}  // namespace

std::vector<HostImport> imports() {
    if (!config::get_bool("Video", "SkipMovies", true)) return {};
    return {
        {kLibrary, "BinkSetOSFileCallbacks", com::fn(&set_os_file_callbacks)},
        {kLibrary, "BinkSetMemory", com::fn(&set_memory)},
        {kLibrary, "BinkStartAsyncThread", com::fn(&start_async_thread)},
        {kLibrary, "BinkSetSoundSystem", com::fn(&set_sound_system)},
        {kLibrary, "BinkGetPlatformInfo", com::fn(&get_platform_info)},
        {kLibrary, "BinkFreeGlobals", com::fn(&free_globals)},
        {kLibrary, "BinkRequestStopAsyncThreadsMulti", com::fn(&stop_async_threads)},
        {kLibrary, "BinkWaitStopAsyncThreadsMulti", com::fn(&stop_async_threads)},
        {kLibrary, "BinkOpenWithOptions", com::fn(&open_with_options)},
        {kLibrary, "BinkClose", com::fn(&movie_call_close)},
        {kLibrary, "BinkDoFrame", com::fn(&movie_do_frame)},
        {kLibrary, "BinkDoFrameAsyncMulti", com::fn(&movie_do_frame_async_multi)},
        {kLibrary, "BinkDoFrameAsyncWait", com::fn(&movie_do_frame_async_wait)},
        {kLibrary, "BinkGetFrameBuffersInfo", com::fn(&movie_get_frame_buffers_info)},
        {kLibrary, "BinkGetKeyFrame", com::fn(&movie_get_key_frame)},
        {kLibrary, "BinkGoto", com::fn(&movie_goto)},
        {kLibrary, "BinkNextFrame", com::fn(&movie_next_frame)},
        {kLibrary, "BinkPause", com::fn(&movie_pause)},
        {kLibrary, "BinkRegisterFrameBuffers", com::fn(&movie_register_frame_buffers)},
        {kLibrary, "BinkSetVolume", com::fn(&movie_set_volume)},
        {kLibrary, "BinkSetWillLoop", com::fn(&movie_set_will_loop)},
        {kLibrary, "BinkShouldSkip", com::fn(&movie_should_skip)},
        {kLibrary, "BinkWait", com::fn(&movie_wait)},
    };
}

}  // namespace xc::bink
