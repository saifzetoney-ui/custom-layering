#include "core/process.h"

#include "core/text.h"
#include "core/xgameruntime.h"

#include <windows.h>

#include <mutex>

namespace xc::process {

namespace {

constexpr const char* kLoader20 = "api-ms-win-core-libraryloader-l1-2-0.dll";
constexpr const char* kLoader21 = "api-ms-win-core-libraryloader-l1-2-1.dll";
constexpr std::wstring_view kRuntimeDll = L"xgameruntime.dll";

struct Game {
    std::uintptr_t base;
    std::wstring path;
    std::filesystem::path run_dir;
};

std::mutex g_lock;
std::optional<Game> g_game;

std::wstring file_name(std::wstring_view path) {
    const auto slash = path.find_last_of(L"\\/");
    std::wstring name(slash == std::wstring_view::npos ? path : path.substr(slash + 1));
    for (wchar_t& c : name)
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    return name;
}

bool is_game_name(std::wstring_view name) {
    std::lock_guard guard(g_lock);
    return g_game && file_name(g_game->path) == file_name(name);
}

std::optional<std::uintptr_t> game_base() {
    std::lock_guard guard(g_lock);
    if (!g_game) return std::nullopt;
    return g_game->base;
}

// The module exporting the runtime entry points (the layer DLL), with its
// reference count raised as LoadLibrary would. Never System32's runtime.
HMODULE runtime_module() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&QueryApiImpl), &module))
        return nullptr;
    static std::once_flag logged;
    std::call_once(logged, [] { eprintln("XGameRuntime: xgameruntime.dll served by the layer"); });
    return module;
}

HMODULE WINAPI load_library_ex_w(const wchar_t* name, HANDLE file, DWORD flags) {
    if (auto text = wide(name); text && is_runtime(*text)) return runtime_module();
    return XC_REAL("kernel32.dll", "LoadLibraryExW", decltype(&LoadLibraryExW))(name, file, flags);
}

HMODULE WINAPI load_library_ex_a(const char* name, HANDLE file, DWORD flags) {
    if (auto text = ansi(name); text && is_runtime(*text)) return runtime_module();
    return XC_REAL("kernel32.dll", "LoadLibraryExA", decltype(&LoadLibraryExA))(name, file, flags);
}

HMODULE WINAPI load_library_w(const wchar_t* name) { return load_library_ex_w(name, nullptr, 0); }

HMODULE WINAPI module_handle_w(const wchar_t* name) {
    const auto text = wide(name);
    if (!text || is_game_name(*text))
        if (auto base = game_base()) return reinterpret_cast<HMODULE>(*base);
    return XC_REAL("kernel32.dll", "GetModuleHandleW", decltype(&GetModuleHandleW))(name);
}

HMODULE WINAPI module_handle_a(const char* name) {
    const auto text = ansi(name);
    if (!text || is_game_name(*text))
        if (auto base = game_base()) return reinterpret_cast<HMODULE>(*base);
    return XC_REAL("kernel32.dll", "GetModuleHandleA", decltype(&GetModuleHandleA))(name);
}

std::optional<std::wstring> game_module_path(HMODULE module) {
    std::lock_guard guard(g_lock);
    if (!g_game) return std::nullopt;
    if (module != nullptr && reinterpret_cast<std::uintptr_t>(module) != g_game->base) return std::nullopt;
    return g_game->path;
}

DWORD WINAPI module_file_name_w(HMODULE module, wchar_t* buffer, DWORD size) {
    if (auto path = game_module_path(module)) return copy_out(*path, buffer, size);
    return XC_REAL("kernel32.dll", "GetModuleFileNameW", decltype(&GetModuleFileNameW))(module, buffer, size);
}

DWORD WINAPI module_file_name_a(HMODULE module, char* buffer, DWORD size) {
    if (auto path = game_module_path(module)) {
        // Install paths here are ASCII; anything else becomes '?'.
        std::string bytes;
        bytes.reserve(path->size());
        for (wchar_t c : *path) bytes.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        return copy_out(bytes, buffer, size);
    }
    return XC_REAL("kernel32.dll", "GetModuleFileNameA", decltype(&GetModuleFileNameA))(module, buffer, size);
}

}  // namespace

void set_game(std::uintptr_t base, const std::filesystem::path& path, const std::filesystem::path& run_dir) {
    std::lock_guard guard(g_lock);
    g_game = Game{base, path.wstring(), run_dir};
}

std::optional<std::filesystem::path> run_dir() {
    std::lock_guard guard(g_lock);
    if (!g_game) return std::nullopt;
    return g_game->run_dir;
}

std::optional<std::wstring> game_folder() {
    std::lock_guard guard(g_lock);
    if (!g_game) return std::nullopt;
    const auto end = g_game->path.find_last_of(L'\\');
    if (end == std::wstring::npos) return std::nullopt;
    return g_game->path.substr(0, end);
}

std::vector<HostImport> imports() {
    const auto at = [](auto function) { return reinterpret_cast<std::uintptr_t>(function); };
    return {
        {kLoader20, "LoadLibraryExW", at(&load_library_ex_w)},
        {kLoader20, "LoadLibraryExA", at(&load_library_ex_a)},
        {kLoader21, "LoadLibraryW", at(&load_library_w)},
        {kLoader20, "GetModuleHandleW", at(&module_handle_w)},
        {kLoader20, "GetModuleHandleA", at(&module_handle_a)},
        {kLoader20, "GetModuleFileNameW", at(&module_file_name_w)},
        {kLoader20, "GetModuleFileNameA", at(&module_file_name_a)},
    };
}

std::uintptr_t resolve(const char* module, const char* name) {
    HMODULE handle = LoadLibraryExW(widen(module).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    FARPROC procedure = handle ? GetProcAddress(handle, name) : nullptr;
    if (!procedure) {
        eprintln("Layer: system export {}!{} is missing", module, name);
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    return reinterpret_cast<std::uintptr_t>(procedure);
}

void set_last_error(std::uint32_t code) { XC_REAL("kernel32.dll", "SetLastError", decltype(&SetLastError))(code); }

std::optional<std::wstring> wide(const wchar_t* text) {
    if (!text) return std::nullopt;
    return std::wstring(text);
}

std::optional<std::wstring> ansi(const char* text) {
    if (!text) return std::nullopt;
    const auto convert = XC_REAL("kernel32.dll", "MultiByteToWideChar", decltype(&MultiByteToWideChar));
    const int len = convert(CP_ACP, 0, text, -1, nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(len), L'\0');
    convert(CP_ACP, 0, text, -1, out.data(), len);
    out.pop_back();
    return out;
}

template <class T>
std::uint32_t copy_out(const std::basic_string<T>& text, T* buffer, std::uint32_t size) {
    if (!buffer || size == 0) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    const size_t len = std::min<size_t>(text.size(), size - 1);
    std::copy_n(text.data(), len, buffer);
    buffer[len] = T{};
    if (text.size() >= size) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return size;
    }
    set_last_error(0);
    return static_cast<std::uint32_t>(len);
}

template std::uint32_t copy_out<wchar_t>(const std::wstring&, wchar_t*, std::uint32_t);
template std::uint32_t copy_out<char>(const std::string&, char*, std::uint32_t);

bool is_runtime(std::wstring_view path) {
    const std::wstring name = file_name(path);
    return name == kRuntimeDll || name == kRuntimeDll.substr(0, kRuntimeDll.size() - 4);
}

}  // namespace xc::process
