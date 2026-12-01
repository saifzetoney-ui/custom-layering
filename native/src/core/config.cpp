#include "core/config.h"

#include "core/text.h"
#include "core/tls.h"

#include <windows.h>

#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>

namespace xc::config {

namespace {

struct Store {
    std::map<std::string, std::string> values;  // "section.key" lower-case -> value
    std::filesystem::path file;
};

std::string trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return std::string(text.substr(first, last - first + 1));
}

const Store& store() {
    static const Store loaded = [] {
        Store s;
        s.file = std::filesystem::path(tls::module_folder()) / L"xbox_compat.ini";
        std::ifstream in(s.file);
        std::string line, section;
        while (std::getline(in, line)) {
            const std::string text = trim(line.substr(0, line.find_first_of(";#")));
            if (text.empty()) continue;
            if (text.front() == '[' && text.back() == ']') {
                section = lower_ascii(trim(std::string_view(text).substr(1, text.size() - 2)));
                continue;
            }
            const auto equals = text.find('=');
            if (equals == std::string::npos) continue;
            s.values[section + "." + lower_ascii(trim(std::string_view(text).substr(0, equals)))] =
                trim(std::string_view(text).substr(equals + 1));
        }
        return s;
    }();
    return loaded;
}

std::optional<std::string> lookup(std::string_view section, std::string_view key) {
    std::string env = "XBOX_COMPAT_";
    for (char c : key) env.push_back(c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c);
    char buffer[256];
    const DWORD len = GetEnvironmentVariableA(env.c_str(), buffer, sizeof buffer);
    if (len > 0 && len < sizeof buffer) return std::string(buffer, len);
    if (len == 0 && GetLastError() != ERROR_ENVVAR_NOT_FOUND) return std::string();  // set but empty
    const auto& values = store().values;
    const auto found = values.find(lower_ascii(section) + "." + lower_ascii(key));
    if (found == values.end()) return std::nullopt;
    return found->second;
}

}  // namespace

bool get_bool(std::string_view section, std::string_view key, bool fallback) {
    const auto value = lookup(section, key);
    if (!value) return fallback;
    const std::string v = lower_ascii(*value);
    if (v == "0" || v == "false" || v == "off" || v == "no") return false;
    return true;  // "1", "true", "on", "" (an environment variable that is merely set)
}

std::int64_t get_int(std::string_view section, std::string_view key, std::int64_t fallback) {
    const auto value = lookup(section, key);
    if (!value) return fallback;
    std::int64_t parsed = fallback;
    std::from_chars(value->data(), value->data() + value->size(), parsed);
    return parsed;
}

std::string get_string(std::string_view section, std::string_view key, std::string_view fallback) {
    const auto value = lookup(section, key);
    return value ? *value : std::string(fallback);
}

void log_overrides() {
    static std::once_flag once;
    std::call_once(once, [] {
        const auto& s = store();
        if (!s.values.empty()) eprintln("Config: {} ({} keys)", narrow(s.file.wstring()), s.values.size());
        for (const auto& [key, value] : s.values) eprintln("Config: {} = {}", key, value);
    });
}

}  // namespace xc::config
