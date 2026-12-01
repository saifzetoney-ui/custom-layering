// Reports faults while a mapped game runs. Port of src/crash.rs: a vectored
// handler sees each exception first, prints fatal ones with a stack walk,
// then lets normal handling continue so the game's own handlers still run.
#pragma once

#include "core/traps.h"

#include <cstdint>
#include <string>
#include <vector>

namespace xc::crash {

// With `continue_asserts`, a one-byte `int 3` inside the image is logged
// once per address and stepped over, as a developer pressing "continue".
void install(std::uintptr_t base, std::size_t size, std::uint64_t preferred_base, bool continue_asserts);

// The running image as recorded by install(), for stubs built later.
traps::ImageInfo image_info();

// Callers of the function calling this, nearest first: `skip` frames above
// that caller are dropped, then up to `count` are described.
std::vector<std::string> callers(std::size_t skip, std::size_t count);

// `image+0xRVA (0x... at the preferred base)` inside the game image,
// `module.dll+0x...` inside another module, or the raw address.
std::string describe(std::uintptr_t address);

}  // namespace xc::crash
