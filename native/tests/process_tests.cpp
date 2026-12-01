// Ports of the src/process.rs, src/paths.rs and src/guard.rs tests.
#include "core/guard.h"
#include "core/paths.h"
#include "core/process.h"
#include "test.h"

TEST(recognises_the_runtime_dll_by_file_name) {
    CHECK(xc::process::is_runtime(L"xgameruntime.dll"));
    CHECK(xc::process::is_runtime(L"C:\\Windows\\System32\\XGameRuntime.DLL"));
    CHECK(xc::process::is_runtime(L"xgameruntime"));
    CHECK(!xc::process::is_runtime(L"xgameruntime2.dll"));
}

TEST(truncates_like_get_module_file_name) {
    const std::wstring text = L"C:\\a\\b.exe";
    wchar_t small[4];
    CHECK_EQ(xc::process::copy_out(text, small, 4), 4u);
    CHECK(std::wstring(small) == L"C:\\");
    wchar_t big[32];
    CHECK_EQ(xc::process::copy_out(text, big, 32), static_cast<std::uint32_t>(text.size()));
    CHECK(std::wstring(big) == text);
}

TEST(leaves_host_paths_alone) {
    CHECK(!xc::paths::translate(L"C:\\Windows\\notepad.exe"));
    CHECK(!xc::paths::translate(L"common:\\data\\version.txt"));
    CHECK(!xc::paths::translate(L"relative\\path"));
}

TEST(treats_write_modes_as_writes) {
    CHECK(xc::guard::writes(L"wb"));
    CHECK(xc::guard::writes(L"a"));
    CHECK(xc::guard::writes(L"r+b"));
    CHECK(!xc::guard::writes(L"rb"));
    CHECK(!xc::guard::writes(L"rt, ccs=UTF-8"));
    CHECK(!xc::guard::writes(L"r, ccs=UNICODE"));
}

#include "core/config.h"

#include <windows.h>

TEST(config_environment_overrides_ini_and_defaults) {
    SetEnvironmentVariableW(L"XBOX_COMPAT_FRAMERATELIMIT", L"144");
    SetEnvironmentVariableW(L"XBOX_COMPAT_ALLOWTEARING", L"off");
    SetEnvironmentVariableW(L"XBOX_COMPAT_TRACEXMEM", L"");
    CHECK_EQ(xc::config::get_int("Present", "FrameRateLimit", 0), std::int64_t{144});
    CHECK(!xc::config::get_bool("Present", "AllowTearing", true));
    CHECK(xc::config::get_bool("Debug", "TraceXmem", false));  // set but empty means on
    CHECK_EQ(xc::config::get_int("Nowhere", "Missing", 7), std::int64_t{7});
    SetEnvironmentVariableW(L"XBOX_COMPAT_FRAMERATELIMIT", nullptr);
    SetEnvironmentVariableW(L"XBOX_COMPAT_ALLOWTEARING", nullptr);
    SetEnvironmentVariableW(L"XBOX_COMPAT_TRACEXMEM", nullptr);
    // Back to the shipped ini next to the binaries.
    CHECK_EQ(xc::config::get_int("Present", "FrameRateLimit", -1), std::int64_t{0});
    CHECK(xc::config::get_bool("Present", "AllowTearing", false));
}
