// HLSL to signed DXIL through the DirectX Shader Compiler (dxcompiler.dll and
// its validator dxil.dll). The DLLs come from the Windows SDK on this machine
// (Windows Kits\10\bin\<version>\x64), or from [Shaders] DxcPath, or from next
// to the layer. Each thread gets its own compiler instance.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xc::shader::dxc {

// The folder dxcompiler.dll is loaded from, or empty when none is found.
const std::filesystem::path& folder();

struct Result {
    bool ok = false;
    std::vector<std::uint8_t> dxil;  // signed DXIL container
    std::string messages;            // errors and warnings
};

// Compiles `source` with entry `entry` for `profile` (e.g. L"cs_6_6").
Result compile(const std::string& source, const wchar_t* entry, const wchar_t* profile);

// The same compile in a child process (`xbox-compat.exe dxc-compile`, next to
// the layer): DXC crashes inside the title's process, whose TLS the launcher
// rearranges, so the layer never loads it there.
Result compile_isolated(const std::string& source, const wchar_t* entry, const wchar_t* profile);

}  // namespace xc::shader::dxc
