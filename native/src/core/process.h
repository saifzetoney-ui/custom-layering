// Process identity for a game running inside the launcher. Port of
// src/process.rs: GetModuleHandle(NULL) returns the game image and
// GetModuleFileName(NULL) its real path. Loading xgameruntime.dll returns
// the layer DLL, which exports the runtime entry points (xgameruntime.cpp).
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace xc {

// A host function that satisfies one named import.
struct HostImport {
    const char* library;
    const char* name;
    std::uintptr_t address;
};

namespace process {

// Records the running game image, before any of its code runs.
void set_game(std::uintptr_t base, const std::filesystem::path& path, const std::filesystem::path& run_dir);
std::optional<std::filesystem::path> run_dir();
// Install folder as UTF-16 without a trailing separator.
std::optional<std::wstring> game_folder();

std::vector<HostImport> imports();

// Address of `name` in a System32 DLL; aborts if missing (core exports).
std::uintptr_t resolve(const char* module, const char* name);
void set_last_error(std::uint32_t code);

// Copies of NUL-terminated strings; nullopt for null. ANSI goes through the
// system code page.
std::optional<std::wstring> wide(const wchar_t* text);
std::optional<std::wstring> ansi(const char* text);

// GetModuleFileName truncation rules over a caller buffer of `size` units.
template <class T>
std::uint32_t copy_out(const std::basic_string<T>& text, T* buffer, std::uint32_t size);

bool is_runtime(std::wstring_view path);

}  // namespace process
}  // namespace xc

// The real Windows function `name` from `module` with type `type`, resolved
// once per call site.
#define XC_REAL(module, name, type)                                                    \
    ([]() -> type {                                                                    \
        static const type function = reinterpret_cast<type>(::xc::process::resolve(module, name)); \
        return function;                                                               \
    }())
