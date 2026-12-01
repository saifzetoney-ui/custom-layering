#include "core/xrefs.h"
#include "test.h"

TEST(finds_calls_jumps_and_loads_through_a_slot) {
    // call [rip+0x1a]; jmp [rip+0x14]; mov rax,[rip+0xd]; call [rip+0]
    const std::uint8_t code[] = {0xff, 0x15, 0x1a, 0, 0, 0, 0xff, 0x25, 0x14, 0, 0, 0, 0x48,
                                 0x8b, 0x05, 0x0d, 0, 0, 0, 0xff, 0x15, 0, 0, 0, 0};
    const std::unordered_map<std::uint32_t, std::size_t> slots{{0x1000 + 0x20, 7}};
    const auto found = xc::xrefs::scan(code, 0x1000, slots);
    const auto& sites = found.at(7);
    CHECK_EQ(sites.size(), std::size_t{3});
    CHECK(sites[0].rva == 0x1000 && sites[0].kind == xc::xrefs::Kind::Call);
    CHECK(sites[1].rva == 0x1006 && sites[1].kind == xc::xrefs::Kind::Jump);
    CHECK(sites[2].rva == 0x100d && sites[2].kind == xc::xrefs::Kind::Load);
}
