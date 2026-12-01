// Host implementation of Xbox DirectStorage (XCRDAPI.dll). Port of
// src/dstorage.rs.
//
// GTA VI gets its factory from DStorageGetFactory(&IID_IDStorageFactoryX,
// &factory) with IID 62959d11-d45f-4884-a0a3-f7862ea243ae (site
// 0x141d8e4f0), not PC DirectStorage's IID. The Xbox interfaces are not
// public: every slot comes from GTA VI's call sites and unknown slots are
// named traps.
//
// IDStorageFactoryX slots seen so far:
// - 4 (+0x20) OpenFile(const WCHAR* path, REFIID, void**): the game first
//   checks the path with GetFileAttributesW (sites 0x1428c8c1e, 0x1428c9d54)
// - 5 (+0x28) CreateStatusArray(UINT32 capacity, PCSTR name, REFIID, void**)
//   (site 0x1428c9522)
// - 8 (+0x40) staging buffer size, called with 0x2000000 (site 0x141d8e515)
// - 10 (+0x50) CreateQueue(const DESC*, REFIID, void**) (site 0x1428c95c7)
#pragma once

#include "core/process.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace xc::dstorage {

std::vector<HostImport> imports();

std::int32_t __stdcall get_factory(const void* iid, void** out);

struct Inflated {
    std::size_t written;
    const char* error;  // null on success
};
// RFC 1950/1951 zlib inflate into `dst`.
Inflated zlib_decompress(std::span<const std::uint8_t> src, std::span<std::uint8_t> dst);

}  // namespace xc::dstorage
