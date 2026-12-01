// Ports of the src/pe.rs tests.
#include "core/pe.h"
#include "test.h"

#include <cstring>

namespace {

void set32(std::vector<std::uint8_t>& data, std::size_t offset, std::uint32_t word) {
    std::memcpy(&data[offset], &word, 4);
}

std::vector<std::uint8_t> fixture() {
    std::vector<std::uint8_t> data(0x400);
    data[0] = 'M';
    data[1] = 'Z';
    set32(data, 0x3c, 0x80);
    std::memcpy(&data[0x80], "PE\0\0", 4);
    data[0x84] = 0x64;
    data[0x85] = 0x86;
    data[0x86] = 1;
    data[0x94] = 0xf0;
    const std::size_t optional = 0x98;
    data[optional] = 0x0b;
    data[optional + 1] = 0x02;
    set32(data, optional + 56, 0x2000);
    set32(data, optional + 60, 0x200);
    set32(data, optional + 108, 16);
    set32(data, optional + 120, 0x1000);
    set32(data, optional + 124, 40);

    const std::size_t section = optional + 0xf0;
    std::memcpy(&data[section], ".idata", 6);
    set32(data, section + 8, 0x300);
    set32(data, section + 12, 0x1000);
    set32(data, section + 16, 0x200);
    set32(data, section + 20, 0x200);

    // The zero lookup RVA exercises the address table fallback.
    set32(data, 0x20c, 0x1040);
    set32(data, 0x210, 0x1060);
    std::memcpy(&data[0x240], "probe.dll\0", 10);
    const std::uint64_t name = 0x1080, ordinal = (1ull << 63) | 7;
    std::memcpy(&data[0x260], &name, 8);
    std::memcpy(&data[0x268], &ordinal, 8);
    std::memcpy(&data[0x282], "Probe\0", 6);
    return data;
}

xc::pe::Image read(const std::vector<std::uint8_t>& data) {
    xc::pe::BufferSource source(data);
    return xc::pe::read(source);
}

}  // namespace

TEST(reads_named_and_ordinal_imports_from_the_address_table) {
    const auto image = read(fixture());
    const auto& library = image.imports.at(0);
    CHECK_EQ(library.name, std::string("probe.dll"));
    CHECK_EQ(library.symbols.size(), std::size_t{2});
    CHECK_EQ(std::get<std::string>(library.symbols[0]), std::string("Probe"));
    CHECK_EQ(std::get<xc::pe::Ordinal>(library.symbols[1]).value, std::uint16_t{7});
}

TEST(rejects_names_pointing_into_zero_filled_section_tails) {
    auto data = fixture();
    set32(data, 0x20c, 0x1200);
    const auto message = xc::test::error_of([&] { read(data); });
    CHECK(!message.empty());
}

TEST(rejects_a_directory_without_a_terminating_descriptor) {
    auto data = fixture();
    set32(data, 0x98 + 124, 20);
    CHECK_EQ(xc::test::error_of([&] { read(data); }), std::string("unterminated import directory"));
}
