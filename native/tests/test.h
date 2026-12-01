// Minimal self-registering test runner (no external framework offline).
#pragma once

#include "core/text.h"

#include <functional>
#include <string>
#include <vector>

namespace xc::test {

struct Case {
    const char* name;
    std::function<void()> body;
};

std::vector<Case>& registry();

struct Register {
    Register(const char* name, std::function<void()> body) { registry().push_back({name, std::move(body)}); }
};

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] inline void failed(const char* file, int line, const std::string& what) {
    throw Failure(std::format("{}:{}: {}", file, line, what));
}

// Runs `body` and returns the message of the xc::Error it throws.
std::string error_of(const std::function<void()>& body);

}  // namespace xc::test

#define XC_CONCAT2(a, b) a##b
#define XC_CONCAT(a, b) XC_CONCAT2(a, b)
#define TEST(name)                                                                   \
    static void name();                                                              \
    static ::xc::test::Register XC_CONCAT(register_, name)(#name, &name);            \
    static void name()

#define CHECK(condition) \
    do { if (!(condition)) ::xc::test::failed(__FILE__, __LINE__, "CHECK(" #condition ")"); } while (0)

#define CHECK_EQ(a, b)                                                                                     \
    do {                                                                                                   \
        const auto& xc_a = (a);                                                                            \
        const auto& xc_b = (b);                                                                            \
        if (!(xc_a == xc_b))                                                                               \
            ::xc::test::failed(__FILE__, __LINE__, std::format("CHECK_EQ({}, {}): {} != {}", #a, #b, xc_a, xc_b)); \
    } while (0)
