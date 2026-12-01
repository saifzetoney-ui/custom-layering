// Small string and formatting helpers shared by the layer.
#pragma once

#include <cstdint>
#include <cstdio>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

namespace xc {

// Malformed input or a refused operation. Messages match the Rust layer's
// so logs and tests read the same.
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] inline void fail(std::string message) { throw Error(std::move(message)); }

// Win32 failure with the system message for GetLastError().
[[noreturn]] void fail_last_error(std::string_view what);

std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view wide);
bool iequals(std::string_view a, std::string_view b);
std::string lower_ascii(std::string_view text);

// Writes to stderr in one call so lines from different threads stay whole.
void eprint(std::string_view line);

template <class... Args>
void eprintln(std::format_string<Args...> format, Args&&... args) {
    std::string line = std::format(format, std::forward<Args>(args)...);
    line.push_back('\n');
    eprint(line);
}

template <class... Args>
void println(std::format_string<Args...> format, Args&&... args) {
    std::string line = std::format(format, std::forward<Args>(args)...);
    line.push_back('\n');
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
}

inline std::uint16_t read16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
inline std::uint32_t read32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
inline std::uint64_t read64(const std::uint8_t* p) {
    return static_cast<std::uint64_t>(read32(p)) | (static_cast<std::uint64_t>(read32(p + 4)) << 32);
}
inline void write64(std::uint8_t* p, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

}  // namespace xc
