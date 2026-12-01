// d3d12_xs.dll host imports. Port of src/d3d12x.rs: entry points, device,
// DXGI bridge, resources, queues and submission, fences, frame pacing,
// allocators and command lists, descriptor heaps, root signatures, views,
// samplers, query heaps, command signatures, pipelines, and the
// XboxBvhBuilder.dll and xg_xs.dll imports.
#pragma once

#include "core/process.h"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace xc::d3d12x {

// Descriptor GTA VI zeroes with one 32-byte store before the call (site 0x141e1cfa9).
inline constexpr std::size_t kVirtualMemoryDescSize = 32;

std::vector<HostImport> imports();

std::int32_t __stdcall configure_virtual_memory(const std::uint8_t* desc);
// The last descriptor passed to D3D12ConfigureVirtualMemoryX.
std::optional<std::array<std::uint8_t, kVirtualMemoryDescSize>> virtual_memory_desc();

}  // namespace xc::d3d12x
