// Host implementation of the Xbox xmem.dll imports. Port of src/xmem.rs.
//
// The GDK reference for xmem is NDA-gated and no GDK is installed, so each
// signature comes from GTA VI's own call sites (noted as `site 0x...`,
// preferred base). Physical memory is emulated in 64 KiB pages: a page is a
// slice of a pagefile-backed section and a physical reservation is a run of
// placeholders, so mapping a page is MapViewOfFile3 into its placeholder.
// Two addresses can map the same page, as on the console.
#pragma once

#include "core/process.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace xc::xmem {

inline constexpr std::size_t kPage = 0x1'0000;
// Title-available memory on Xbox Series X, reported as the working-set limit.
inline constexpr std::uint64_t kTitleMemory = 13'824ull * 1024 * 1024;
inline constexpr std::size_t kStatisticsSize = 0x78;

std::vector<HostImport> imports();

// A contiguous range of mapped Xbox pages inside one Windows file mapping.
// The handle stays valid even if the game removes its CPU views.
struct Backing {
    std::shared_ptr<void> section;  // keeps the section handle open
    void* handle;
    std::uint64_t offset;
};
std::optional<Backing> mapped_backing(std::uintptr_t address, std::size_t size);

// GPU-visible CPU pool shared with Direct3D (protect 0x2404 at startup).
void* allocate_shared_pool(std::size_t size);

// The entry points, exposed for the tests and other modules.
void* __stdcall alloc(std::size_t size, std::uint64_t attributes);
void __stdcall free(void* pointer, std::uint64_t attributes);
std::size_t alignment(std::uint64_t attributes);
void* __stdcall virtual_alloc(void* address, std::size_t size, std::uint32_t type, std::uint64_t attributes,
                              std::uint32_t protect);
int __stdcall virtual_free(void* address, std::size_t size, std::uint32_t free_type);
int __stdcall allocate_physical_pages(std::uint64_t attributes, std::size_t* count, std::uint64_t* pages);
int __stdcall free_physical_pages(std::size_t count, const std::uint64_t* pages);
void* __stdcall map_physical_pages(void* address, std::size_t count, const std::uint64_t* pages);
int __stdcall map_physical_pages_scatter(void* const* addresses, std::size_t count, const std::uint64_t* pages);
int __stdcall working_set_statistics(std::uint32_t kind, std::uint8_t* stats);
int __stdcall tools_memory_available();
int __stdcall transfer_memory(std::uint32_t direction, std::size_t bytes);

// Maps, at each 64 KiB page of [destination, destination+bytes), the physical
// page currently mapped at the matching page of `source` (source 0 unmaps the
// destination). Destination pages must lie in a physical reservation. False
// if any page could not be mapped; the others are still mapped.
bool alias_pages(std::uintptr_t destination, std::uintptr_t source, std::size_t bytes);

// Test views of the bookkeeping.
bool has_view(std::uintptr_t address);
bool has_reservation(std::uintptr_t base);
std::vector<std::pair<std::uintptr_t, std::size_t>> placeholder_runs(std::uintptr_t base);

}  // namespace xc::xmem
