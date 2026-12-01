// Ports of the src/xmem.rs tests.
#include "core/xmem.h"
#include "test.h"

#include <windows.h>

#include <cstring>

using namespace xc::xmem;

namespace {

constexpr std::uint32_t kReservePhysical = 0x2040'2000;
constexpr std::uint32_t kReservePlaceholder = 0x0004'0000;
constexpr std::uint32_t kReplacePlaceholder = 0x0000'4000;
constexpr std::uint32_t kFreePreservePlaceholder = 0x2;

std::uint8_t* slot(void* region, std::size_t i) { return static_cast<std::uint8_t*>(region) + i * kPage; }

std::uint32_t read_u32(void* at) {
    std::uint32_t value;
    std::memcpy(&value, at, 4);
    return value;
}

void write_u32(void* at, std::uint32_t value) { std::memcpy(at, &value, 4); }

// Size of the Windows region that starts at `address`.
std::size_t region_size(std::uintptr_t address) {
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof info) == 0) throw std::runtime_error("query");
    if (reinterpret_cast<std::uintptr_t>(info.BaseAddress) != address) throw std::runtime_error("base");
    return info.RegionSize;
}

using Runs = std::vector<std::pair<std::uintptr_t, std::size_t>>;

}  // namespace

TEST(allocates_aligned_zeroed_blocks_and_frees_them) {
    void* pool = alloc(0x60000, 0xF0814000);
    CHECK(pool && reinterpret_cast<std::uintptr_t>(pool) % kPage == 0);
    auto* small = static_cast<std::uint8_t*>(alloc(0x80, 0));
    CHECK(small && reinterpret_cast<std::uintptr_t>(small) % 16 == 0);
    for (int i = 0; i < 0x80; ++i) CHECK(small[i] == 0);
    xc::xmem::free(pool, 0xF0814000);
    xc::xmem::free(small, 0);
    xc::xmem::free(nullptr, 0);
    CHECK_EQ(alignment(0x1F000000), std::size_t{1} << 31);
}

TEST(maps_aliases_and_unmaps_physical_pages) {
    void* region = virtual_alloc(nullptr, 4 * kPage, kReservePhysical, 3, 4);
    CHECK(region);
    std::size_t count = 2;
    std::uint64_t pages[2] = {};
    CHECK_EQ(allocate_physical_pages(0x380, &count, pages), 1);
    CHECK_EQ(count, std::size_t{2});
    for (auto p : pages) CHECK(p != 0 && p % 16 == 0 && p < (1ull << 25));

    // Map both pages at slots 0-1, then page 0 again at slot 3.
    CHECK(map_physical_pages(region, 2, pages) == region);
    CHECK(map_physical_pages(slot(region, 3), 1, pages) == slot(region, 3));
    const auto backing = mapped_backing(reinterpret_cast<std::uintptr_t>(region), 2 * kPage);
    CHECK(backing && backing->offset == 0);
    CHECK(!mapped_backing(reinterpret_cast<std::uintptr_t>(slot(region, 1)), 2 * kPage));
    write_u32(slot(region, 0), 0xfeed);
    write_u32(slot(region, 1), 0xbeef);
    CHECK_EQ(read_u32(slot(region, 3)), 0xfeedu);  // the alias sees the page

    // Scatter page 1 into slot 2 and unmap slot 3.
    void* addresses[2] = {slot(region, 2), slot(region, 3)};
    const std::uint64_t scatter[2] = {pages[1], 0};
    CHECK_EQ(map_physical_pages_scatter(addresses, 2, scatter), 1);
    CHECK_EQ(read_u32(slot(region, 2)), 0xbeefu);
    CHECK(!mapped_backing(reinterpret_cast<std::uintptr_t>(slot(region, 1)), 2 * kPage));
    CHECK(!has_view(reinterpret_cast<std::uintptr_t>(slot(region, 3))));

    // A range straddling the reservation's end and unknown pages are refused.
    CHECK(map_physical_pages(slot(region, 3), 2, pages) == nullptr);
    const std::uint64_t bogus[1] = {0x10ull << 21};
    CHECK(map_physical_pages(slot(region, 3), 1, bogus) == nullptr);

    CHECK_EQ(free_physical_pages(2, pages), 1);
    CHECK_EQ(virtual_free(region, 0, MEM_RELEASE), 1);
    CHECK(!has_reservation(reinterpret_cast<std::uintptr_t>(region)));
}

TEST(splits_placeholders_on_map_and_merges_them_on_unmap) {
    void* region = virtual_alloc(nullptr, 4 * kPage, kReservePhysical, 0x21, 4);
    const auto base = reinterpret_cast<std::uintptr_t>(region);
    CHECK_EQ(region_size(base), 4 * kPage);  // one placeholder before use

    std::size_t count = 1;
    std::uint64_t page[1] = {};
    CHECK_EQ(allocate_physical_pages(0x380, &count, page), 1);
    void* middle = slot(region, 2);
    CHECK(map_physical_pages(middle, 1, page) == middle);
    CHECK(placeholder_runs(base) == Runs({{base, 2 * kPage}, {base + 3 * kPage, kPage}}));
    CHECK_EQ(region_size(base), 2 * kPage);
    CHECK_EQ(region_size(base + 2 * kPage), kPage);
    write_u32(middle, 42);

    CHECK(map_physical_pages(middle, 1, nullptr) == middle);
    CHECK(placeholder_runs(base) == Runs({{base, 4 * kPage}}));
    CHECK_EQ(region_size(base), 4 * kPage);  // merged back into one

    CHECK_EQ(free_physical_pages(1, page), 1);
    CHECK_EQ(virtual_free(region, 0, MEM_RELEASE), 1);
}

TEST(split_reservation_keeps_first_mapped_pages_in_virtual_order) {
    void* base = virtual_alloc(nullptr, 2 * kPage, kReservePlaceholder, 7, 1);
    CHECK(base);
    void* high = slot(base, 1);
    CHECK_EQ(virtual_free(base, kPage, MEM_RELEASE | kFreePreservePlaceholder), 1);
    const std::uint32_t replace = kReservePhysical | kReplacePlaceholder;
    CHECK(virtual_alloc(base, kPage, replace, 7, 4) == base);
    CHECK(virtual_alloc(high, kPage, replace, 7, 4) == high);

    std::size_t count = 2;
    std::uint64_t pages[2] = {};
    CHECK_EQ(allocate_physical_pages(0, &count, pages), 1);
    CHECK(map_physical_pages(high, 1, &pages[0]) == high);
    write_u32(high, 0xfedc);
    CHECK(map_physical_pages(base, 1, &pages[1]) == base);
    const auto backing = mapped_backing(reinterpret_cast<std::uintptr_t>(base), 2 * kPage);
    CHECK(backing && backing->offset == 0);
    CHECK_EQ(read_u32(high), 0xfedcu);
    CHECK_EQ(read_u32(base), 0u);

    // The first page keeps its bytes even if a later alias changes VA.
    CHECK(map_physical_pages(base, 1, &pages[0]) == base);
    CHECK_EQ(read_u32(base), 0xfedcu);
    CHECK(!mapped_backing(reinterpret_cast<std::uintptr_t>(base), 2 * kPage));
    CHECK_EQ(free_physical_pages(count, pages), 1);
    CHECK_EQ(virtual_free(base, 0, MEM_RELEASE), 1);
    CHECK_EQ(virtual_free(high, 0, MEM_RELEASE), 1);
}

TEST(reserves_24_gib_as_one_placeholder) {
    constexpr std::size_t kSize = 24ull << 30;
    void* region = virtual_alloc(nullptr, kSize, kReservePhysical, 0x21, 4);
    CHECK(region);
    CHECK_EQ(region_size(reinterpret_cast<std::uintptr_t>(region)), kSize);
    std::size_t count = 1;
    std::uint64_t page[1] = {};
    CHECK_EQ(allocate_physical_pages(0x380, &count, page), 1);
    void* last = static_cast<std::uint8_t*>(region) + kSize - kPage;
    CHECK(map_physical_pages(last, 1, page) == last);
    write_u32(last, 7);
    CHECK_EQ(free_physical_pages(1, page), 1);
    CHECK_EQ(region_size(reinterpret_cast<std::uintptr_t>(region)), kSize);  // unmapped and merged
    CHECK_EQ(virtual_free(region, 0, MEM_RELEASE), 1);
}

TEST(plain_virtual_alloc_and_free_reach_windows) {
    void* block = virtual_alloc(nullptr, 0x20000, 0x20003000, 0x183, 0x22004);
    CHECK(block);
    write_u32(block, 7);
    CHECK_EQ(virtual_free(block, 0, MEM_RELEASE), 1);
}

TEST(shares_the_startup_pool_through_one_section) {
    void* pool = virtual_alloc(nullptr, 3 * kPage, 0x20003000, 0, 0x2404);
    CHECK(pool);
    const auto backing = mapped_backing(reinterpret_cast<std::uintptr_t>(pool) + kPage, kPage);
    CHECK(backing && backing->offset == kPage && backing->handle != nullptr);
    CHECK_EQ(virtual_free(pool, 0, MEM_RELEASE), 1);
    CHECK(!mapped_backing(reinterpret_cast<std::uintptr_t>(pool), kPage));
}

TEST(reports_working_set_and_no_tools_memory) {
    std::uint8_t stats[kStatisticsSize];
    std::memset(stats, 0xff, sizeof stats);
    CHECK_EQ(working_set_statistics(0x20000001, stats), 1);
    CHECK_EQ(tools_memory_available(), 0);
    CHECK_EQ(transfer_memory(1, 0x200000), 0);
    std::uint64_t limit, used;
    std::memcpy(&limit, stats, 8);
    std::memcpy(&used, stats + 8, 8);
    CHECK_EQ(limit, kTitleMemory);
    CHECK(used < limit);
    for (std::size_t i = 16; i < kStatisticsSize; ++i) CHECK(stats[i] == 0);
}

TEST(aliases_pool_pages_into_another_reservation_and_unmaps_them) {
    void* pool = virtual_alloc(nullptr, 2 * kPage, kReservePhysical, 0x21, 4);
    void* tiled = virtual_alloc(nullptr, 2 * kPage, kReservePhysical, 0x21, 4);
    std::size_t count = 1;
    std::uint64_t page[1] = {};
    CHECK_EQ(allocate_physical_pages(0x380, &count, page), 1);
    CHECK(map_physical_pages(pool, 1, page) == pool);
    write_u32(pool, 0x51ab);
    const auto destination = reinterpret_cast<std::uintptr_t>(slot(tiled, 1));
    CHECK(alias_pages(destination, reinterpret_cast<std::uintptr_t>(pool), kPage));
    CHECK_EQ(read_u32(slot(tiled, 1)), 0x51abu);  // same physical page
    CHECK(!alias_pages(destination, reinterpret_cast<std::uintptr_t>(slot(pool, 1)), kPage));  // nothing mapped there
    CHECK(alias_pages(destination, 0, kPage));
    CHECK(!has_view(destination));
    CHECK_EQ(free_physical_pages(1, page), 1);
    CHECK_EQ(virtual_free(pool, 0, MEM_RELEASE), 1);
    CHECK_EQ(virtual_free(tiled, 0, MEM_RELEASE), 1);
}
