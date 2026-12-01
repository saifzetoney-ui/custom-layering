// Runtime toggles: xbox_compat.ini next to the layer, overridden per key by
// environment variables XBOX_COMPAT_<KEY> (key upper-cased). Every key here
// changes behaviour somewhere; they are documented in xbox_compat.ini.
//
//   [Present]  AllowTearing      1   flip-model tearing for VRR when the display supports it
//              WaitableSwapChain 1   frame-latency waitable object, max latency 1
//              FrameRateLimit    0   0 = the title's own pacing (slot 78); N = pace frame events at N fps
//   [Memory]   ImportWholeSection 0  1 = import the whole xmem section as a D3D12 heap (old path)
//   [Shaders]  DxcPath           ""  folder holding dxcompiler.dll and dxil.dll (default: next to the layer, then the Windows SDK)
//   [Debug]    D3D12Debug, TraceXmem, TracePSO, TraceFiles, StopOnAssert (0/1)
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace xc::config {

bool get_bool(std::string_view section, std::string_view key, bool fallback);
std::int64_t get_int(std::string_view section, std::string_view key, std::int64_t fallback);
std::string get_string(std::string_view section, std::string_view key, std::string_view fallback);

// Prints every key the ini or environment set, once.
void log_overrides();

}  // namespace xc::config
