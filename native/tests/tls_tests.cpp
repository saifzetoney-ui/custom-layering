#include "core/tls.h"
#include "test.h"

#include <intrin.h>

#include <thread>

TEST(carrier_blocks_start_with_the_template_on_old_and_new_threads) {
    std::vector<std::uint8_t> template_bytes;
    for (std::uint8_t i = 1; i <= 32; ++i) template_bytes.push_back(i);
    auto carrier = xc::tls::Carrier::load(template_bytes, 16);
    const std::uint32_t index = carrier.index();
    const auto read = [index] {
        auto** vector = reinterpret_cast<std::uint8_t**>(__readgsqword(0x58));
        return std::vector<std::uint8_t>(vector[index], vector[index] + 48);
    };
    auto expected = template_bytes;
    expected.resize(48, 0);
    CHECK(read() == expected);
    std::vector<std::uint8_t> other;
    std::thread([&] { other = read(); }).join();
    CHECK(other == expected);
}
