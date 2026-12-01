// Console drive letters to host folders. Port of src/paths.rs: the title's
// package is mounted at G:\, which maps to the install folder. Writes there
// still meet the install-folder guard.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace xc::paths {

// `path` with a console drive replaced by its host folder, or nullopt.
std::optional<std::wstring> translate(std::wstring_view path);

// The caller's pointer, or a translated copy held in `storage`.
const wchar_t* translate_ptr(const wchar_t* path, std::optional<std::wstring>& storage);

}  // namespace xc::paths
