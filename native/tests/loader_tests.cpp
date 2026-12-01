// Ports of the src/loader.rs tests.
#include "core/loader.h"
#include "core/probes.h"
#include "test.h"

#include <windows.h>

#include <cstring>
#include <thread>

using namespace xc;

namespace {

struct Probe {
    pe::FileSource file;
    pe::Image image;
    explicit Probe(const wchar_t* name) : file(loader::probe_path(name).wstring()), image(pe::read(file)) {}
};

std::uint64_t host_clear() { return reinterpret_cast<std::uint64_t>(&probes::probe_host_clear); }

}  // namespace

TEST(binds_the_named_import_once_and_rejects_a_second_write) {
    Probe probe(L"xbox_compat_relocation_probe.exe");
    loader::MappedImage mapped(probe.image, probe.file);
    const std::size_t slot = mapped.bind_named(probe.image, probes::kProbeLibrary, probes::kProbeImport, host_clear());
    CHECK_EQ(read64(mapped.bytes().data() + slot), host_clear());
    CHECK_EQ(test::error_of([&] { mapped.bind_named(probe.image, probes::kProbeLibrary, probes::kProbeImport, host_clear()); }),
             std::string("import slot does not match its unbound name"));
    CHECK_EQ(read64(mapped.bytes().data() + slot), host_clear());
}

TEST(enters_the_probe_and_calls_the_bound_host_function) {
    for (std::uint32_t seed : {0u, probes::kEntrySeed, 0xffffffffu}) {
        const auto report = probes::run_entry_probe(seed);
        CHECK_EQ(report.result, probes::mix(probes::mix(seed)) ^ 0x5a5a5a5au);
        CHECK_EQ(report.calls.size(), std::size_t{2});
        CHECK_EQ(report.imports, std::size_t{1});
    }
}

TEST(gives_each_thread_its_own_tls_block_and_runs_callbacks) {
    // Two probes at once: each needs its own carrier and index.
    probes::TlsReport a{}, b{};
    std::string error_a, error_b;
    std::thread ta([&] { try { a = probes::run_tls_probe(); } catch (const std::exception& e) { error_a = e.what(); } });
    std::thread tb([&] { try { b = probes::run_tls_probe(); } catch (const std::exception& e) { error_b = e.what(); } });
    ta.join();
    tb.join();
    CHECK_EQ(error_a, std::string());
    CHECK_EQ(error_b, std::string());
    CHECK(a.index != b.index);
    CHECK_EQ(a.callbacks, std::size_t{1});
    CHECK_EQ(a.thread_counter, probes::kTlsCounterStart + 1);
}

TEST(rejects_a_template_larger_than_the_carrier_reserve) {
    const std::vector<std::uint8_t> big(64 * 1024);
    CHECK(test::error_of([&] { tls::Carrier::load(big, 1); }).starts_with("TLS template needs 65537 bytes"));
}

TEST(registers_the_probe_unwind_table) {
    Probe probe(L"xbox_compat_entry_probe.exe");
    loader::MappedImage mapped(probe.image, probe.file);
    const HostImport host{probes::kEntryLibrary, probes::kEntryImport, host_clear()};
    mapped.bind_all(probe.image, std::span(&host, 1));
    const auto loaded = mapped.seal(probe.image);
    CHECK(loaded->functions() >= 1);
    DWORD64 base = 0;
    CHECK(RtlLookupFunctionEntry(loaded->base() + loaded->entry(), &base, nullptr) != nullptr);
    CHECK_EQ(base, loaded->base());
}

TEST(binds_system_imports_and_traps_the_rest) {
    Probe probe(L"xbox_compat_relocation_probe.exe");
    loader::MappedImage mapped(probe.image, probe.file);
    const auto reports = mapped.bind_imports(probe.image, {});
    bool saw_graphics = false;
    for (const auto& report : reports) {
        if (iequals(report.name, probes::kProbeLibrary)) {
            saw_graphics = true;
            CHECK(!report.loaded);
            CHECK_EQ(report.missing.size(), std::size_t{1});
            CHECK_EQ(report.missing[0], std::string(probes::kProbeImport));
        } else {
            CHECK(report.loaded && report.missing.empty() && report.resolved > 0);
        }
    }
    CHECK(saw_graphics);
    for (const auto& library : probe.image.imports) {
        if (!iequals(library.name, probes::kProbeLibrary)) continue;
        const std::size_t slot = loader::import_slot(probe.image, library.address_table, 0);
        const auto trap = static_cast<std::uintptr_t>(read64(mapped.bytes().data() + slot));
        CHECK_EQ(traps::import_at(trap).value_or(""),
                 std::format("{}!{}", probes::kProbeLibrary, probes::kProbeImport));
    }
}

TEST(refuses_to_bind_an_image_with_unresolved_imports) {
    Probe probe(L"xbox_compat_entry_probe.exe");
    loader::MappedImage mapped(probe.image, probe.file);
    CHECK_EQ(test::error_of([&] { mapped.bind_all(probe.image, {}); }),
             std::format("unresolved import {}!{}", probes::kEntryLibrary, probes::kEntryImport));
}
