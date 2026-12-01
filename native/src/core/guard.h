// Keeps the game's install folder read-only. Port of src/guard.rs: opening
// for write, creating, deleting, renaming or changing attributes inside the
// install folder fails with access denied, through the Win32 and CRT entry
// points the game imports. Reads pass through (with G:\ translated).
// XBOX_COMPAT_TRACE_FILES=1 prints every path opened, queried or searched.
#pragma once

#include "core/process.h"

#include <string_view>
#include <vector>

namespace xc::guard {

std::vector<HostImport> imports();

// True for fopen modes that write, append or create; only the part before
// a ',' (such as ", ccs=UTF-8") is the mode.
bool writes(std::wstring_view mode);

}  // namespace xc::guard
