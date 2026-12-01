// Loader self-checks against project-built probe executables. Port of the
// probe runners in src/loader.rs.
#pragma once

#include <cstdint>
#include <vector>

namespace xc::probes {

inline constexpr std::uint32_t kEntrySeed = 0x12345678;
inline constexpr std::uint32_t kTlsCounterStart = 0x1000;  // COUNTER_START in fixtures/tls_probe.cpp
inline constexpr const char* kProbeLibrary = "xbox_compat_graphics_imports.dll";
inline constexpr const char* kProbeImport = "xbox_compat_clear_rgba";
inline constexpr const char* kEntryLibrary = "xbox_compat_probe_host.dll";
inline constexpr const char* kEntryImport = "xbox_compat_probe_mix";

std::uint32_t mix(std::uint32_t value);

using Clear = std::uint32_t(__stdcall*)(void* context, std::uint32_t rgba);
// Bound to the relocation probe's graphics import; only its address is read.
std::uint32_t __stdcall probe_host_clear(void* context, Clear clear, std::uint32_t rgba);

struct EntryReport {
    std::uint64_t base;
    std::uint32_t entry;
    std::size_t marker, imports;
    std::vector<std::uintptr_t> calls;
    std::uint32_t result, expected;
};

struct TlsReport {
    std::uint32_t index;
    std::size_t callbacks;
    std::uint32_t process_attaches;
    std::uint32_t main[3];
    std::uint32_t main_attached, thread_counter, thread_attached, thread_detaches;
};

// Maps the entry probe, binds its one import to a recording host function,
// seals it and calls its entry point on this thread.
EntryReport run_entry_probe(std::uint32_t seed);
// Maps the TLS probe, carries its TLS, runs process attach, and checks
// per-thread data and thread callbacks on this and a new thread.
TlsReport run_tls_probe();

}  // namespace xc::probes
