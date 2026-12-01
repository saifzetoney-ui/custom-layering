#include "test.h"

#include <cstdio>
#include <cstring>

namespace xc::test {

std::vector<Case>& registry() {
    static std::vector<Case> cases;
    return cases;
}

std::string error_of(const std::function<void()>& body) {
    try {
        body();
    } catch (const xc::Error& error) {
        return error.what();
    }
    throw Failure("expected an xc::Error, none was thrown");
}

}  // namespace xc::test

// Usage: xbox_compat_tests [substring]
int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int passed = 0, failed = 0, skipped = 0;
    for (const auto& test : xc::test::registry()) {
        if (filter && !std::strstr(test.name, filter)) {
            ++skipped;
            continue;
        }
        try {
            test.body();
            std::printf("test %s ... ok\n", test.name);
            ++passed;
        } catch (const std::exception& error) {
            std::printf("test %s ... FAILED\n    %s\n", test.name, error.what());
            ++failed;
        }
    }
    std::printf("test result: %s. %d passed; %d failed; %d filtered out\n", failed ? "FAILED" : "ok", passed, failed,
                skipped);
    return failed ? 1 : 0;
}
