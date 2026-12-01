#include "core/paths.h"

#include "core/process.h"

namespace xc::paths {

std::optional<std::wstring> translate(std::wstring_view path) {
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return std::nullopt;
    const wchar_t drive = path[0];
    if (drive != L'G' && drive != L'g') return std::nullopt;
    auto root = process::game_folder();
    if (!root) return std::nullopt;
    std::wstring out = std::move(*root);
    out.push_back(L'\\');
    for (wchar_t c : path.substr(3)) out.push_back(c == L'/' ? L'\\' : c);
    return out;
}

const wchar_t* translate_ptr(const wchar_t* path, std::optional<std::wstring>& storage) {
    storage.reset();
    if (path) storage = translate(path);
    return storage ? storage->c_str() : path;
}

}  // namespace xc::paths
