#include "core/traps.h"
#include "test.h"

#include <cstring>

TEST(builds_one_named_stub_per_import) {
    const xc::traps::ImageInfo image{0x1000, 0x1000, 0x140000000};
    std::vector<std::uintptr_t> addresses;
    const auto stubs = xc::traps::build({"a.dll!One", "b.dll!Two"}, image, addresses);
    CHECK_EQ(addresses[1] - addresses[0], std::uintptr_t{32});
    CHECK_EQ(xc::traps::import_at(addresses[1]).value_or(""), std::string("b.dll!Two"));
    const auto* code = reinterpret_cast<const std::uint8_t*>(addresses[0]);
    const std::uint8_t prologue[] = {0x48, 0x8b, 0x14, 0x24, 0xb9};
    CHECK(std::memcmp(code, prologue, 5) == 0);
    CHECK(code[9] == 0xff && code[10] == 0x25);
}
