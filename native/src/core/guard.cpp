#include "core/guard.h"

#include "core/paths.h"
#include "core/config.h"
#include "core/text.h"

#include <windows.h>

#include <cstdio>
#include <mutex>
#include <set>

namespace xc::guard {

namespace {

constexpr const char* kFile10 = "api-ms-win-core-file-l1-1-0.dll";
constexpr const char* kFile20 = "api-ms-win-core-file-l2-1-0.dll";
constexpr const char* kCrtStdio = "api-ms-win-crt-stdio-l1-1-0.dll";
constexpr const char* kCrtFilesystem = "api-ms-win-crt-filesystem-l1-1-0.dll";
constexpr int kEacces = 13;

// Access bits that write file data, metadata or security, or delete.
constexpr DWORD kWriteAccess = GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED | FILE_WRITE_DATA | FILE_APPEND_DATA |
                               FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER;

std::mutex g_blocked_lock;
std::set<std::wstring> g_blocked;

std::optional<std::wstring> full_path(const std::wstring& path) {
    const auto get = XC_REAL("kernel32.dll", "GetFullPathNameW", decltype(&GetFullPathNameW));
    std::wstring out(1024, L'\0');
    for (;;) {
        const DWORD len = get(path.c_str(), static_cast<DWORD>(out.size()), out.data(), nullptr);
        if (len == 0) return std::nullopt;
        if (len < out.size()) {
            out.resize(len);
            return out;
        }
        out.resize(len);
    }
}

std::wstring lower(std::wstring text) {
    if (!text.empty())
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, text.data(), static_cast<int>(text.size()), text.data(),
                      static_cast<int>(text.size()), nullptr, nullptr, 0);
    return text;
}

// True if `path` names the install folder or something inside it.
bool inside_game_folder(const std::wstring& path) {
    const auto folder = process::game_folder();
    if (!folder) return false;
    const auto full = full_path(path);
    if (!full) return false;
    const std::wstring f = lower(*folder), p = lower(*full);
    return p == f || (p.size() > f.size() && p.compare(0, f.size(), f) == 0 && p[f.size()] == L'\\');
}

bool tracing() {
    static const bool on = [] {
        wchar_t value[2];
        const bool legacy = GetEnvironmentVariableW(L"XBOX_COMPAT_TRACE_FILES", value, 2) != 0 ||
                            GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        return config::get_bool("Debug", "TraceFiles", legacy);
    }();
    return on;
}

void trace(const char* operation, const wchar_t* path, bool ok) {
    if (tracing()) eprintln("File: {} {} -> {}", operation, narrow(path ? path : L""), ok ? "ok" : "failed");
}

// Records and reports a blocked write once per path.
void blocked(const char* operation, const std::wstring& path) {
    bool first;
    {
        std::lock_guard guard(g_blocked_lock);
        first = g_blocked.insert(path).second;
    }
    if (first) eprintln("Guard: blocked {} in the game folder: {}", operation, narrow(path));
}

// Denies the call if `path` is inside the install folder.
bool deny(const char* operation, const wchar_t* path) {
    if (!path) return false;
    const std::wstring text(path);
    if (!inside_game_folder(text)) return false;
    blocked(operation, text);
    process::set_last_error(ERROR_ACCESS_DENIED);
    return true;
}

void set_errno(int code) {
    using Errno = int* (__cdecl*)();
    *XC_REAL("ucrtbase.dll", "_errno", Errno)() = code;
}

DWORD WINAPI file_attributes_w(const wchar_t* path) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    const DWORD attributes =
        XC_REAL("kernel32.dll", "GetFileAttributesW", decltype(&GetFileAttributesW))(path);
    trace("attributes", path, attributes != INVALID_FILE_ATTRIBUTES);
    return attributes;
}

DWORD WINAPI file_attributes_a(const char* path) {
    if (auto text = process::ansi(path))
        if (auto translated = paths::translate(*text)) return file_attributes_w(translated->c_str());
    const DWORD attributes =
        XC_REAL("kernel32.dll", "GetFileAttributesA", decltype(&GetFileAttributesA))(path);
    if (tracing()) trace("attributes", process::ansi(path).value_or(L"").c_str(), attributes != INVALID_FILE_ATTRIBUTES);
    return attributes;
}

BOOL WINAPI file_attributes_ex_w(const wchar_t* path, GET_FILEEX_INFO_LEVELS level, void* info) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    const BOOL ok =
        XC_REAL("kernel32.dll", "GetFileAttributesExW", decltype(&GetFileAttributesExW))(path, level, info);
    trace("attributes", path, ok != 0);
    return ok;
}

HANDLE WINAPI find_first_file_w(const wchar_t* path, WIN32_FIND_DATAW* data) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    const HANDLE handle = XC_REAL("kernel32.dll", "FindFirstFileW", decltype(&FindFirstFileW))(path, data);
    trace("search", path, handle != INVALID_HANDLE_VALUE);
    return handle;
}

HANDLE WINAPI create_file_w(const wchar_t* path, DWORD access, DWORD share, SECURITY_ATTRIBUTES* security,
                            DWORD disposition, DWORD flags, HANDLE template_file) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    const bool writing = (access & kWriteAccess) != 0 || disposition == CREATE_NEW || disposition == CREATE_ALWAYS ||
                         disposition == OPEN_ALWAYS || disposition == TRUNCATE_EXISTING ||
                         (flags & FILE_FLAG_DELETE_ON_CLOSE) != 0;
    if (writing && deny("open for write", path)) return INVALID_HANDLE_VALUE;
    const HANDLE handle = XC_REAL("kernel32.dll", "CreateFileW", decltype(&CreateFileW))(
        path, access, share, security, disposition, flags, template_file);
    trace("open", path, handle != INVALID_HANDLE_VALUE);
    return handle;
}

BOOL WINAPI create_directory_w(const wchar_t* path, SECURITY_ATTRIBUTES* security) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    if (deny("create directory", path)) return FALSE;
    return XC_REAL("kernel32.dll", "CreateDirectoryW", decltype(&CreateDirectoryW))(path, security);
}

BOOL WINAPI delete_file_w(const wchar_t* path) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    if (deny("delete", path)) return FALSE;
    return XC_REAL("kernel32.dll", "DeleteFileW", decltype(&DeleteFileW))(path);
}

BOOL WINAPI remove_directory_w(const wchar_t* path) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    if (deny("remove directory", path)) return FALSE;
    return XC_REAL("kernel32.dll", "RemoveDirectoryW", decltype(&RemoveDirectoryW))(path);
}

BOOL WINAPI set_file_attributes_w(const wchar_t* path, DWORD attributes) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    if (deny("change attributes", path)) return FALSE;
    return XC_REAL("kernel32.dll", "SetFileAttributesW", decltype(&SetFileAttributesW))(path, attributes);
}

BOOL WINAPI move_file_ex_w(const wchar_t* from, const wchar_t* to, DWORD flags) {
    std::optional<std::wstring> from_storage, to_storage;
    from = paths::translate_ptr(from, from_storage);
    to = paths::translate_ptr(to, to_storage);
    if (deny("move from", from) || deny("move to", to)) return FALSE;
    return XC_REAL("kernel32.dll", "MoveFileExW", decltype(&MoveFileExW))(from, to, flags);
}

using WfopenFn = FILE*(__cdecl*)(const wchar_t*, const wchar_t*);
using FopenFn = FILE*(__cdecl*)(const char*, const char*);
using RemoveFn = int(__cdecl*)(const char*);

FILE* __cdecl wfopen(const wchar_t* path, const wchar_t* mode) {
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    if (path && mode && writes(mode) && inside_game_folder(path)) {
        blocked("open for write", path);
        set_errno(kEacces);
        return nullptr;
    }
    return XC_REAL("ucrtbase.dll", "_wfopen", WfopenFn)(path, mode);
}

FILE* __cdecl fopen_hook(const char* path, const char* mode) {
    const auto wide_path = process::ansi(path);
    const auto wide_mode = process::ansi(mode);
    if (wide_path)
        if (auto translated = paths::translate(*wide_path))
            return wfopen(translated->c_str(), wide_mode.value_or(L"").c_str());
    if (wide_path && wide_mode && writes(*wide_mode) && inside_game_folder(*wide_path)) {
        blocked("open for write", *wide_path);
        set_errno(kEacces);
        return nullptr;
    }
    return XC_REAL("ucrtbase.dll", "fopen", FopenFn)(path, mode);
}

int __cdecl remove_hook(const char* path) {
    if (const auto text = process::ansi(path)) {
        // The package is read-only, so a translated path is always inside it.
        if (auto translated = paths::translate(*text)) {
            blocked("delete", *translated);
            set_errno(kEacces);
            return -1;
        }
        if (inside_game_folder(*text)) {
            blocked("delete", *text);
            set_errno(kEacces);
            return -1;
        }
    }
    return XC_REAL("ucrtbase.dll", "remove", RemoveFn)(path);
}

}  // namespace

bool writes(std::wstring_view mode) {
    for (wchar_t c : mode) {
        if (c == L',') break;
        if (c == L'w' || c == L'a' || c == L'+') return true;
    }
    return false;
}

std::vector<HostImport> imports() {
    const auto at = [](auto function) { return reinterpret_cast<std::uintptr_t>(function); };
    return {
        {kFile10, "CreateFileW", at(&create_file_w)},
        {kFile10, "GetFileAttributesW", at(&file_attributes_w)},
        {kFile10, "GetFileAttributesA", at(&file_attributes_a)},
        {kFile10, "GetFileAttributesExW", at(&file_attributes_ex_w)},
        {kFile10, "FindFirstFileW", at(&find_first_file_w)},
        {kFile10, "CreateDirectoryW", at(&create_directory_w)},
        {kFile10, "DeleteFileW", at(&delete_file_w)},
        {kFile10, "RemoveDirectoryW", at(&remove_directory_w)},
        {kFile10, "SetFileAttributesW", at(&set_file_attributes_w)},
        {kFile20, "MoveFileExW", at(&move_file_ex_w)},
        {kCrtStdio, "fopen", at(&fopen_hook)},
        {kCrtStdio, "_wfopen", at(&wfopen)},
        {kCrtFilesystem, "remove", at(&remove_hook)},
    };
}

}  // namespace xc::guard
