#include "core/xmem.h"

#include "core/config.h"
#include "core/text.h"

#include <windows.h>

#include <psapi.h>

#include <atomic>
#include <chrono>
#include <iterator>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

namespace xc::xmem {

namespace {

constexpr const char* kLibrary = "xmem.dll";
constexpr std::uint32_t kMemPhysical = 0x0040'0000;
constexpr std::uint32_t kFreePreservePlaceholder = 0x2;   // splits a placeholder
constexpr std::uint32_t kFreeCoalescePlaceholders = 0x1;  // merges adjacent placeholders
constexpr std::uint32_t kMemTopDown = 0x0010'0000;
// Allocation-type bits passed to Windows. GTA VI also sets MEM_LARGE_PAGES
// (0x20000000), which needs a privilege and means nothing for emulated pages.
constexpr std::uint32_t kPassedTypeBits = MEM_COMMIT | MEM_RESERVE | kMemTopDown;
// Placeholder flags have the same values on Xbox and PC. GTA VI reserves
// with MEM_RESERVE_PLACEHOLDER, splits with VirtualFree(MEM_RELEASE |
// MEM_PRESERVE_PLACEHOLDER) and replaces each piece with
// MEM_REPLACE_PLACEHOLDER | MEM_PHYSICAL (sites 0x141e8649a to 0x141e8666c).
constexpr std::uint32_t kReservePlaceholder = 0x0004'0000;
constexpr std::uint32_t kReplacePlaceholder = 0x0000'4000;
// GTA VI packs page numbers as 21-bit fields of pfn >> 4 (site 0x141e6c35b).
constexpr std::size_t kMaxPages = (1u << 21) - 1;

// Windows 10 placeholder APIs live in kernelbase (onecore.lib otherwise).
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                        MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
#define VIRTUAL_ALLOC2 XC_REAL("kernelbase.dll", "VirtualAlloc2", VirtualAlloc2Fn)
#define MAP_VIEW_OF_FILE3 XC_REAL("kernelbase.dll", "MapViewOfFile3", MapViewOfFile3Fn)
#define UNMAP_VIEW_OF_FILE2 XC_REAL("kernelbase.dll", "UnmapViewOfFile2", UnmapViewOfFile2Fn)

// The real VirtualFree, so this module never re-enters its own hook.
BOOL real_virtual_free(void* address, SIZE_T size, DWORD type) {
    return XC_REAL("kernel32.dll", "VirtualFree", decltype(&VirtualFree))(address, size, type);
}

std::optional<std::size_t> round_to_page(std::size_t size) {
    if (size > SIZE_MAX - (kPage - 1)) return std::nullopt;
    return (size + kPage - 1) & ~(kPage - 1);
}

// ---- XMemAlloc / XMemFree ---------------------------------------------------

struct Block {
    bool heap;
    std::size_t size;
    std::size_t align;
};

std::mutex g_blocks_lock;
std::map<std::uintptr_t, Block> g_blocks;
std::atomic<std::size_t> g_allocated{0};

// Committed read-write pages aligned to `align` (a power of two).
void* virtual_aligned(std::size_t size, std::size_t align) {
    const auto rounded = round_to_page(std::max<std::size_t>(size, 1));
    if (!rounded) return nullptr;
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = align > kPage ? align : 0;
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    return VIRTUAL_ALLOC2(nullptr, nullptr, *rounded, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE,
                          align > kPage ? &parameter : nullptr, align > kPage ? 1 : 0);
}

// ---- Physical pages -----------------------------------------------------------

// A pagefile-backed section holding one XMemAllocatePhysicalPages batch.
struct Section {
    HANDLE handle;
    std::mutex slots_lock;
    std::vector<std::size_t> slots;  // physical page index for each 64 KiB slot
    explicit Section(HANDLE h) : handle(h) {}
    // Views that still map it keep the section alive until unmapped.
    ~Section() { CloseHandle(handle); }
};

struct Page {
    std::shared_ptr<Section> section;
    std::uint64_t offset;
    bool mapped_once;
};

struct Reservation {
    std::size_t size;
    DWORD protect;
    std::optional<std::pair<std::uintptr_t, std::size_t>> layout;
    // Unmapped runs, start -> length, each one Windows placeholder. A run is
    // split only when a page is mapped into it and merged when the page is
    // unmapped, so a reservation stays one placeholder until pages are mapped.
    // GTA VI reserves 16 or 24 GiB this way.
    std::map<std::uintptr_t, std::size_t> placeholders;

    // Makes the 64 KiB slot at `address` its own placeholder and takes it out
    // of the unmapped runs, ready for MapViewOfFile3.
    bool carve(std::uintptr_t address) {
        auto it = placeholders.upper_bound(address);
        if (it == placeholders.begin()) return false;
        --it;
        const std::uintptr_t start = it->first, end = it->first + it->second;
        if (address >= end) return false;
        if (it->second != kPage &&
            !real_virtual_free(reinterpret_cast<void*>(address), kPage, MEM_RELEASE | kFreePreservePlaceholder))
            return false;
        placeholders.erase(it);
        if (address > start) placeholders.emplace(start, address - start);
        if (address + kPage < end) placeholders.emplace(address + kPage, end - address - kPage);
        return true;
    }

    // Returns the unmapped slot at `address` to the runs, merging neighbours.
    void restore(std::uintptr_t address) {
        std::optional<std::uintptr_t> left;
        auto it = placeholders.lower_bound(address);
        if (it != placeholders.begin()) {
            auto prev = std::prev(it);
            if (prev->first + prev->second == address) left = prev->first;
        }
        std::optional<std::size_t> right;
        if (auto next = placeholders.find(address + kPage); next != placeholders.end()) right = next->second;
        const std::uintptr_t start = left.value_or(address);
        const std::uintptr_t end = address + kPage + right.value_or(0);
        if ((left || right) &&
            real_virtual_free(reinterpret_cast<void*>(start), end - start, MEM_RELEASE | kFreeCoalescePlaceholders)) {
            if (right) placeholders.erase(address + kPage);
            placeholders[start] = end - start;
            return;
        }
        placeholders[address] = kPage;
    }
};

struct Physical {
    std::vector<std::optional<Page>> pages;
    std::vector<std::size_t> unused;
    std::map<std::uintptr_t, Reservation> reservations;
    std::map<std::uintptr_t, std::size_t> views;  // mapped address -> page index
    std::map<std::uintptr_t, std::size_t> split_layouts;
    std::map<std::uintptr_t, std::pair<std::size_t, std::shared_ptr<Section>>> shared_allocations;

    Reservation* reservation_at(std::uintptr_t address, std::size_t size, std::uintptr_t* base_out = nullptr) {
        auto it = reservations.upper_bound(address);
        if (it == reservations.begin()) return nullptr;
        --it;
        if (address > SIZE_MAX - size || address + size > it->first + it->second.size) return nullptr;
        if (base_out) *base_out = it->first;
        return &it->second;
    }

    std::optional<std::size_t> page(std::uint64_t number) const {
        if (number == 0 || (number & 0xf) != 0) return std::nullopt;
        const std::size_t index = static_cast<std::size_t>(number >> 4) - 1;
        if (index >= pages.size() || !pages[index]) return std::nullopt;
        return index;
    }

    // Before either zero-filled page is exposed, choose backing offsets that
    // match the original placeholder's virtual order. PFNs and already mapped
    // pages keep their identity, including when aliased later.
    void order_unmapped_page(std::uintptr_t address, std::size_t index) {
        std::uintptr_t base = 0;
        const Reservation* reservation = reservation_at(address, 1, &base);
        if (!reservation || !reservation->layout) return;
        const auto [layout, size] = *reservation->layout;
        if (index >= pages.size() || !pages[index] || pages[index]->mapped_once) return;
        const auto section = pages[index]->section;
        std::lock_guard guard(section->slots_lock);
        auto& slots = section->slots;
        if (slots.size() != size / kPage) return;
        const std::size_t desired = (address - layout) / kPage;
        const std::size_t old = static_cast<std::size_t>(pages[index]->offset / kPage);
        if (desired >= slots.size() || old == desired) return;
        const std::size_t other = slots[desired];
        if (other >= pages.size() || !pages[other] || pages[other]->mapped_once || pages[other]->section != section)
            return;
        pages[index]->offset = desired * kPage;
        pages[other]->offset = old * kPage;
        std::swap(slots[old], slots[desired]);
    }

    std::optional<Backing> mapped_backing(std::uintptr_t address, std::size_t size) const {
        if (size == 0 || address % kPage != 0 || size % kPage != 0 || address > SIZE_MAX - size) return std::nullopt;
        const std::uintptr_t end = address + size;
        if (auto it = shared_allocations.upper_bound(address); it != shared_allocations.begin()) {
            --it;
            if (end <= it->first + it->second.first)
                return Backing{it->second.second, it->second.second->handle, address - it->first};
        }
        const std::uintptr_t last = (end - 1) & ~(kPage - 1);
        auto it = views.lower_bound(address);
        if (it == views.end() || it->first != address || it->first > last) return std::nullopt;
        const auto& page = pages[it->second];
        if (!page) return std::nullopt;
        std::uintptr_t next = address;
        for (++it; it != views.end() && it->first <= last; ++it) {
            next += kPage;
            const auto& neighbor = pages[it->second];
            if (!neighbor || it->first != next || neighbor->section != page->section ||
                neighbor->offset != page->offset + (it->first - address))
                return std::nullopt;
        }
        if (next != last) return std::nullopt;
        return Backing{page->section, page->section->handle, page->offset};
    }

    // Points the 64 KiB slot at `address` at `page`, or unmaps it for nullopt.
    // The view takes the reservation's CPU protection.
    bool map(std::uintptr_t address, std::optional<std::size_t> page) {
        if (page) order_unmapped_page(address, *page);
        Reservation* reservation = reservation_at(address, kPage);
        if (!reservation) return false;
        if (views.erase(address)) {
            if (!UNMAP_VIEW_OF_FILE2(GetCurrentProcess(), reinterpret_cast<void*>(address), MEM_PRESERVE_PLACEHOLDER))
                return false;
            reservation->restore(address);
        }
        if (!page) return true;
        if (!pages[*page]) return false;
        if (!reservation->carve(address)) return false;
        const Page& source = *pages[*page];
        void* view = MAP_VIEW_OF_FILE3(source.section->handle, GetCurrentProcess(), reinterpret_cast<void*>(address),
                                       source.offset, kPage, MEM_REPLACE_PLACEHOLDER, reservation->protect, nullptr, 0);
        if (reinterpret_cast<std::uintptr_t>(view) != address) {
            reservation->restore(address);
            return false;
        }
        pages[*page]->mapped_once = true;
        views[address] = *page;
        return true;
    }

    // Unmaps every page in the reservation at `base` and releases its
    // placeholders. False if `base` is not a reservation of ours.
    bool release(std::uintptr_t base) {
        auto found = reservations.find(base);
        if (found == reservations.end()) return false;
        const std::size_t size = found->second.size;
        std::vector<std::uintptr_t> mapped;
        for (auto it = views.lower_bound(base); it != views.end() && it->first < base + size; ++it)
            mapped.push_back(it->first);
        for (std::uintptr_t va : mapped) map(va, std::nullopt);
        const Reservation reservation = std::move(reservations.at(base));
        reservations.erase(base);
        for (const auto& [start, len] : reservation.placeholders)
            real_virtual_free(reinterpret_cast<void*>(start), 0, MEM_RELEASE);
        return true;
    }
};

std::mutex g_physical_lock;
Physical g_physical;

std::uint64_t page_number(std::size_t index) { return static_cast<std::uint64_t>(index + 1) << 4; }

// CPU protection for an Xbox protect value. The low byte is the Windows
// PAGE_* value; higher bits (0x800, 0x2000, 0x20000 in GTA VI) select GPU
// behaviour and are dropped. Sections are read-write, so views only take
// no-access, read-only or read-write.
DWORD cpu_protect(std::uint32_t xbox) {
    switch (xbox & 0xff) {
        case 0x01: return PAGE_NOACCESS;
        case 0x02:
        case 0x20: return PAGE_READONLY;
        default: return PAGE_READWRITE;
    }
}

std::optional<std::size_t> host_commit_headroom() {
    PERFORMANCE_INFORMATION perf{};
    if (!GetPerformanceInfo(&perf, sizeof perf)) return std::nullopt;
    return (perf.CommitLimit > perf.CommitTotal ? perf.CommitLimit - perf.CommitTotal : 0) * perf.PageSize;
}

HANDLE create_section(std::size_t bytes) {
    return CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                              static_cast<DWORD>(std::uint64_t{bytes} >> 32), static_cast<DWORD>(bytes), nullptr);
}

HANDLE create_physical_page_section(std::size_t bytes) {
    HANDLE handle = create_section(bytes);
    for (int delay_ms : {100, 200, 400}) {
        if (handle) break;
        const DWORD error = GetLastError();
        if (error != ERROR_COMMITMENT_LIMIT && error != ERROR_NO_SYSTEM_RESOURCES) break;
        // No physical-page or mapping locks are held while waiting.
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        handle = create_section(bytes);
    }
    return handle;
}

// Turns a placeholder the game split off itself into a physical reservation.
// It must be exactly one placeholder of `size` bytes.
void* adopt_placeholder(void* address, std::size_t size, DWORD protect) {
    MEMORY_BASIC_INFORMATION info{};
    const bool exact = VirtualQuery(address, &info, sizeof info) != 0 && info.BaseAddress == address &&
                       info.RegionSize == size && info.State == MEM_RESERVE &&
                       reinterpret_cast<std::uintptr_t>(address) % kPage == 0 && size % kPage == 0;
    if (!exact) return nullptr;
    std::lock_guard guard(g_physical_lock);
    const auto base = reinterpret_cast<std::uintptr_t>(address);
    std::optional<std::pair<std::uintptr_t, std::size_t>> layout;
    if (auto it = g_physical.split_layouts.upper_bound(base); it != g_physical.split_layouts.begin()) {
        --it;
        if (base - it->first <= it->second && size <= it->second - (base - it->first)) layout = *it;
    }
    g_physical.reservations[base] = Reservation{size, protect, layout, {{base, size}}};
    if (layout) {
        const auto [start, total] = *layout;
        std::size_t covered = 0;
        for (auto it = g_physical.reservations.lower_bound(start);
             it != g_physical.reservations.end() && it->first < start + total; ++it)
            if (it->second.layout == layout) covered += it->second.size;
        if (covered == total) g_physical.split_layouts.erase(start);
    }
    return address;
}

// Reserves one placeholder covering `size` bytes; slots split off as mapped.
void* reserve_physical(void* address, std::size_t size, DWORD protect) {
    const auto rounded = round_to_page(std::max<std::size_t>(size, 1));
    if (!rounded || reinterpret_cast<std::uintptr_t>(address) % kPage != 0) return nullptr;
    void* base = VIRTUAL_ALLOC2(nullptr, address, *rounded, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
                                nullptr, 0);
    if (base) {
        const auto start = reinterpret_cast<std::uintptr_t>(base);
        std::lock_guard guard(g_physical_lock);
        g_physical.reservations[start] = Reservation{*rounded, protect, std::nullopt, {{start, *rounded}}};
    }
    return base;
}

bool tracing() {
    static const bool on = [] {
        wchar_t value[2];
        const bool legacy = GetEnvironmentVariableW(L"XBOX_COMPAT_TRACE_XMEM", value, 2) != 0 ||
                            GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        return config::get_bool("Debug", "TraceXmem", legacy);
    }();
    return on;
}

void* __stdcall traced_virtual_alloc(void* address, std::size_t size, std::uint32_t type, std::uint64_t attributes,
                                     std::uint32_t protect) {
    void* result = virtual_alloc(address, size, type, attributes, protect);
    if (tracing() || !result)
        eprintln("xmem: XMemVirtualAlloc(0x{:x} bytes, type 0x{:x}, attributes 0x{:x}, protect 0x{:x}) -> 0x{:x}", size,
                 type, attributes, protect, reinterpret_cast<std::uintptr_t>(result));
    return result;
}

int __stdcall traced_allocate_physical_pages(std::uint64_t attributes, std::size_t* count, std::uint64_t* pages) {
    const std::size_t wanted = count ? *count : 0;
    const int result = allocate_physical_pages(attributes, count, pages);
    if (tracing() || result == 0)
        eprintln("xmem: XMemAllocatePhysicalPages({} pages, attributes 0x{:x}) -> {}", wanted, attributes, result);
    return result;
}

void* __stdcall traced_map_physical_pages(void* address, std::size_t count, const std::uint64_t* pages) {
    void* result = map_physical_pages(address, count, pages);
    if (tracing() || !result)
        eprintln("xmem: XMemMapPhysicalPages(0x{:x}, {} pages) -> 0x{:x}", reinterpret_cast<std::uintptr_t>(address),
                 count, reinterpret_cast<std::uintptr_t>(result));
    return result;
}

}  // namespace

// Alignment for an XMemAlloc attribute word. GTA VI passes 0xF0814000 for
// pools sized in 64 KiB multiples (sites 0x141d6be29, 0x145b52570) and 0
// otherwise: bits 14-15 = page-size code (1), bits 24-28 = alignment
// exponent (16), i.e. 64 KiB pages aligned to 64 KiB.
// FILL: check dwPageSize/dwAlignment in XALLOC_ATTRIBUTES (GDK xmem.h) once a
// GDK is available; the decode fits every value GTA VI passes.
std::size_t alignment(std::uint64_t attributes) {
    const std::uint64_t exponent = (attributes >> 24) & 0x1f;
    const std::uint64_t page_size = (attributes >> 14) & 0x3;
    std::size_t align = exponent == 0 ? 16 : std::size_t{1} << exponent;
    if (page_size != 0) align = std::max(align, kPage);
    return std::max<std::size_t>(align, 16);
}

// PVOID XMemAlloc(SIZE_T size, ULONGLONG attributes): rcx = size, rdx =
// attributes, rax = block or null (sites 0x141d6be29, 0x142474572). Zeroed.
void* __stdcall alloc(std::size_t size, std::uint64_t attributes) {
    const std::size_t align = alignment(attributes);
    void* pointer;
    Block block{};
    if (align <= 4096) {
        const std::size_t bytes = std::max<std::size_t>(size, 1);
        pointer = _aligned_malloc(bytes, align);
        if (pointer) std::memset(pointer, 0, bytes);
        block = {true, size, align};
    } else {
        pointer = virtual_aligned(size, align);
        block = {false, size, align};
    }
    if (!pointer) return nullptr;
    g_allocated.fetch_add(size);
    std::lock_guard guard(g_blocks_lock);
    g_blocks[reinterpret_cast<std::uintptr_t>(pointer)] = block;
    return pointer;
}

// void XMemFree(PVOID block, ULONGLONG attributes) (sites 0x1424745f8,
// 0x1443ae9a1). Null and unknown pointers are ignored.
void __stdcall free(void* pointer, std::uint64_t) {
    Block block;
    {
        std::lock_guard guard(g_blocks_lock);
        auto it = g_blocks.find(reinterpret_cast<std::uintptr_t>(pointer));
        if (it == g_blocks.end()) return;
        block = it->second;
        g_blocks.erase(it);
    }
    g_allocated.fetch_sub(block.size);
    if (block.heap) _aligned_free(pointer);
    else real_virtual_free(pointer, 0, MEM_RELEASE);
}

// PVOID XMemVirtualAlloc(PVOID address, SIZE_T size, DWORD type, ULONGLONG
// attributes, DWORD protect): five arguments, the fifth on the stack (sites
// 0x141e6c1cb, 0x14193e220, 0x141d6e64f). Types seen: 0x20003000,
// 0x20402000, 0x20403000. MEM_RESERVE | MEM_PHYSICAL without MEM_COMMIT
// reserves addresses for XMemMapPhysicalPages.
void* __stdcall virtual_alloc(void* address, std::size_t size, std::uint32_t type, std::uint64_t,
                              std::uint32_t protect) {
    // The startup GPU-visible CPU pool (protect 0x2404); its buffers must
    // share the same bytes with Direct3D.
    if (!address && (type & ~0x2000'0000u) == (MEM_RESERVE | MEM_COMMIT) && protect == 0x2404)
        return allocate_shared_pool(size);
    const DWORD cpu = cpu_protect(protect);
    if ((type & kMemPhysical) && !(type & MEM_COMMIT)) {
        if (type & kReplacePlaceholder) return adopt_placeholder(address, size, cpu);
        return reserve_physical(address, size, cpu);
    }
    if (type & kReservePlaceholder) {
        void* base = VIRTUAL_ALLOC2(nullptr, address, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
                                    nullptr, 0);
        if (base) {
            std::lock_guard guard(g_physical_lock);
            g_physical.split_layouts[reinterpret_cast<std::uintptr_t>(base)] = size;
        }
        return base;
    }
    void* result = VirtualAlloc(address, size, type & kPassedTypeBits, cpu);
    if (!result) {
        const DWORD code = GetLastError();
        eprintln("xmem: Windows VirtualAlloc failed for {} bytes: os error {}", size, code);
        SetLastError(code);
    }
    return result;
}

void* allocate_shared_pool(std::size_t size) {
    const auto rounded = round_to_page(size);
    if (!rounded || *rounded == 0) return nullptr;
    HANDLE handle = create_section(*rounded);
    if (!handle) return nullptr;
    auto section = std::make_shared<Section>(handle);
    void* view = MAP_VIEW_OF_FILE3(handle, GetCurrentProcess(), nullptr, 0, *rounded, 0, PAGE_READWRITE, nullptr, 0);
    if (view) {
        std::lock_guard guard(g_physical_lock);
        g_physical.shared_allocations[reinterpret_cast<std::uintptr_t>(view)] = {*rounded, std::move(section)};
    }
    return view;
}

// BOOL VirtualFree(PVOID, SIZE_T, DWORD) from api-ms-win-core-memory.
// Releasing a physical reservation unmaps its pages and frees its
// placeholders. Everything else goes to Windows.
int __stdcall virtual_free(void* address, std::size_t size, std::uint32_t free_type) {
    if (free_type == MEM_RELEASE && size == 0) {
        std::lock_guard guard(g_physical_lock);
        const auto base = reinterpret_cast<std::uintptr_t>(address);
        if (g_physical.shared_allocations.contains(base)) {
            if (!UNMAP_VIEW_OF_FILE2(GetCurrentProcess(), address, 0)) return 0;
            g_physical.shared_allocations.erase(base);
            return 1;
        }
        if (g_physical.release(base)) return 1;
        // Keep the lock across release and bookkeeping: Windows can reuse this
        // address immediately and a new reservation may record a layout.
        const BOOL ok = real_virtual_free(address, 0, MEM_RELEASE);
        if (ok) g_physical.split_layouts.erase(base);
        return ok ? 1 : 0;
    }
    // On failure Windows has set the thread's last error for the caller.
    return real_virtual_free(address, size, free_type) ? 1 : 0;
}

// BOOL XMemAllocatePhysicalPages(ULONGLONG attributes, PULONG_PTR count,
// PULONG_PTR pages): ecx = attributes (0x380, 0x280), rdx = in/out count,
// r8 = array of u64 page numbers; the caller checks the count came back
// unchanged (sites 0x141e6c22d, 0x141e866e4). Pages are 64 KiB, zeroed.
int __stdcall allocate_physical_pages(std::uint64_t, std::size_t* count, std::uint64_t* pages) {
    if (!count || !pages) return 0;
    const std::size_t wanted = *count;
    if (wanted == 0) return 1;
    if (wanted > SIZE_MAX / kPage) return 0;
    const std::size_t bytes = wanted * kPage;
    HANDLE handle = create_physical_page_section(bytes);
    if (!handle) {
        const DWORD error = GetLastError();
        if (auto available = host_commit_headroom())
            eprintln("xmem: CreateFileMappingW failed for {} bytes (commit headroom {} bytes): os error {}", bytes,
                     *available, error);
        else
            eprintln("xmem: CreateFileMappingW failed for {} bytes: os error {}", bytes, error);
        *count = 0;
        return 0;
    }
    auto section = std::make_shared<Section>(handle);
    std::lock_guard guard(g_physical_lock);
    std::lock_guard slots_guard(section->slots_lock);
    if (g_physical.pages.size() - g_physical.unused.size() + wanted > kMaxPages) {
        eprintln("xmem: physical page table cannot allocate {} pages", wanted);
        *count = 0;
        return 0;
    }
    section->slots.reserve(wanted);
    for (std::size_t i = 0; i < wanted; ++i) {
        Page page{section, i * kPage, false};
        std::size_t index;
        if (!g_physical.unused.empty()) {
            index = g_physical.unused.back();
            g_physical.unused.pop_back();
            g_physical.pages[index] = std::move(page);
        } else {
            g_physical.pages.emplace_back(std::move(page));
            index = g_physical.pages.size() - 1;
        }
        section->slots.push_back(index);
        pages[i] = page_number(index);
    }
    return 1;
}

// BOOL XMemFreePhysicalPages(ULONG_PTR count, PULONG_PTR pages) (sites
// 0x141e6c32d, 0x141e868e2). Pages still mapped are unmapped first.
int __stdcall free_physical_pages(std::size_t count, const std::uint64_t* pages) {
    if (!pages) return 0;
    std::lock_guard guard(g_physical_lock);
    int ok = 1;
    for (std::size_t i = 0; i < count; ++i) {
        const auto index = g_physical.page(pages[i]);
        if (!index) {
            ok = 0;
            continue;
        }
        std::vector<std::uintptr_t> mapped;
        for (const auto& [va, page] : g_physical.views)
            if (page == *index) mapped.push_back(va);
        for (std::uintptr_t va : mapped) g_physical.map(va, std::nullopt);
        g_physical.pages[*index].reset();
        g_physical.unused.push_back(*index);
    }
    return ok;
}

// PVOID XMemMapPhysicalPages(PVOID address, ULONG_PTR count, PULONG_PTR
// pages): rcx = address in a physical reservation, rdx = count, r8 = page
// array; rax checked for null (sites 0x141e6c295, 0x141e86738). A null
// array or a zero entry unmaps.
void* __stdcall map_physical_pages(void* address, std::size_t count, const std::uint64_t* pages) {
    const auto base = reinterpret_cast<std::uintptr_t>(address);
    std::lock_guard guard(g_physical_lock);
    if (base % kPage != 0 || count > SIZE_MAX / kPage || !g_physical.reservation_at(base, count * kPage))
        return nullptr;
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t number = pages ? pages[i] : 0;
        std::optional<std::size_t> page;
        if (number != 0) {
            page = g_physical.page(number);
            if (!page) return nullptr;
        }
        if (!g_physical.map(base + i * kPage, page)) return nullptr;
    }
    return address;
}

// BOOL XMemMapPhysicalPagesScatter(PVOID* addresses, ULONG_PTR count,
// PULONG_PTR pages): rcx = address array, edx = count, r8 = page array or
// null to unmap all (sites 0x140b18dde, 0x140f2cc3e).
int __stdcall map_physical_pages_scatter(void* const* addresses, std::size_t count, const std::uint64_t* pages) {
    if (!addresses) return 0;
    std::lock_guard guard(g_physical_lock);
    for (std::size_t i = 0; i < count; ++i) {
        const auto address = reinterpret_cast<std::uintptr_t>(addresses[i]);
        const std::uint64_t number = pages ? pages[i] : 0;
        if (address % kPage != 0 || !g_physical.reservation_at(address, kPage)) return 0;
        std::optional<std::size_t> page;
        if (number != 0) {
            page = g_physical.page(number);
            if (!page) return 0;
        }
        if (!g_physical.map(address, page)) return 0;
    }
    return 1;
}

// BOOL XMemGetWorkingSetStatistics(DWORD kind, STATS* stats): ecx = kind
// (0x2000000A, 0x20000001), rdx = a 0x78-byte buffer (sites 0x142216008,
// 0x14247454e). The caller reads +0x00 - +0x08 as free bytes, so +0x00 is
// the title memory limit and +0x08 the bytes allocated through xmem.
// FILL: name the remaining fields (+0x10/+0x18 u64, +0x48/+0x4c u32 read in
// the tools path at 0x14221604c) from the GDK's xmem.h.
int __stdcall working_set_statistics(std::uint32_t, std::uint8_t* stats) {
    if (!stats) return 0;
    std::size_t physical;
    {
        std::lock_guard guard(g_physical_lock);
        physical = (g_physical.pages.size() - g_physical.unused.size()) * kPage;
    }
    const std::uint64_t used = g_allocated.load() + physical;
    std::memset(stats, 0, kStatisticsSize);
    std::memcpy(stats, &kTitleMemory, 8);
    std::memcpy(stats + 8, &used, 8);
    return 1;
}

// BOOL XMemIsToolsMemAvailable(void) (site 0x142215fd7). Retail consoles
// have no tools memory; GTA VI calls this only from a debug path.
int __stdcall tools_memory_available() { return 0; }

// BOOL XMemTransferMemory(DWORD direction, SIZE_T bytes): ecx = 1, rdx =
// bytes rounded to 2 MiB (site 0x14221608e). No tools memory to move.
int __stdcall transfer_memory(std::uint32_t, std::size_t) { return 0; }

std::optional<Backing> mapped_backing(std::uintptr_t address, std::size_t size) {
    std::lock_guard guard(g_physical_lock);
    return g_physical.mapped_backing(address, size);
}

bool alias_pages(std::uintptr_t destination, std::uintptr_t source, std::size_t bytes) {
    if (destination % kPage != 0 || source % kPage != 0 || bytes % kPage != 0) return false;
    std::lock_guard guard(g_physical_lock);
    bool ok = true;
    for (std::size_t offset = 0; offset < bytes; offset += kPage) {
        std::optional<std::size_t> page;
        if (source != 0) {
            const auto view = g_physical.views.find(source + offset);
            if (view == g_physical.views.end()) {
                ok = false;  // nothing mapped at the source page
                continue;
            }
            page = view->second;
        }
        ok &= g_physical.map(destination + offset, page);
    }
    return ok;
}

bool has_view(std::uintptr_t address) {
    std::lock_guard guard(g_physical_lock);
    return g_physical.views.contains(address);
}

bool has_reservation(std::uintptr_t base) {
    std::lock_guard guard(g_physical_lock);
    return g_physical.reservations.contains(base);
}

std::vector<std::pair<std::uintptr_t, std::size_t>> placeholder_runs(std::uintptr_t base) {
    std::lock_guard guard(g_physical_lock);
    const auto& runs = g_physical.reservations.at(base).placeholders;
    return {runs.begin(), runs.end()};
}

std::vector<HostImport> imports() {
    const auto at = [](auto function) { return reinterpret_cast<std::uintptr_t>(function); };
    return {
        {kLibrary, "XMemAlloc", at(&alloc)},
        {kLibrary, "XMemAllocDefault", at(&alloc)},
        {kLibrary, "XMemFree", at(&free)},
        {kLibrary, "XMemFreeDefault", at(&free)},
        {kLibrary, "XMemVirtualAlloc", at(&traced_virtual_alloc)},
        {kLibrary, "XMemAllocatePhysicalPages", at(&traced_allocate_physical_pages)},
        {kLibrary, "XMemFreePhysicalPages", at(&free_physical_pages)},
        {kLibrary, "XMemMapPhysicalPages", at(&traced_map_physical_pages)},
        {kLibrary, "XMemMapPhysicalPagesScatter", at(&map_physical_pages_scatter)},
        {kLibrary, "XMemGetWorkingSetStatistics", at(&working_set_statistics)},
        {kLibrary, "XMemIsToolsMemAvailable", at(&tools_memory_available)},
        {kLibrary, "XMemTransferMemory", at(&transfer_memory)},
        // Physical reservations are runs of placeholders the plain VirtualFree
        // cannot release in one call, so the game's VirtualFree comes here.
        {"api-ms-win-core-memory-l1-1-0.dll", "VirtualFree", at(&virtual_free)},
    };
}

}  // namespace xc::xmem
