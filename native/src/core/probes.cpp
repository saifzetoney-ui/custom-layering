#include "core/probes.h"

#include "core/loader.h"
#include "core/text.h"

#include <windows.h>

#include <cstring>
#include <thread>

namespace xc::probes {

namespace {

constexpr char kEntryMarker[] = "XC_ENTRY_PROBE1!";
constexpr std::size_t kMarkerSize = 16;

using ProbeEntry = std::uint32_t(__stdcall*)(std::uint32_t);

// Marker addresses the entry probe passed to the host, in call order.
thread_local std::vector<std::uintptr_t> t_mix_calls;

std::uint32_t __stdcall probe_host_mix(std::uint32_t value, const std::uint8_t* marker) {
    t_mix_calls.push_back(reinterpret_cast<std::uintptr_t>(marker));
    return mix(value);
}

std::size_t find_unique(std::span<const std::uint8_t> bytes, const char* marker, const char* what) {
    std::optional<std::size_t> found;
    for (std::size_t at = 0; at + kMarkerSize <= bytes.size(); ++at) {
        if (std::memcmp(bytes.data() + at, marker, kMarkerSize) != 0) continue;
        if (found) fail(std::format("{} marker is ambiguous", what));
        found = at;
    }
    if (!found) fail(std::format("{} marker is missing", what));
    return *found;
}

}  // namespace

std::uint32_t __stdcall probe_host_clear(void* context, Clear clear, std::uint32_t rgba) { return clear(context, rgba); }

std::uint32_t mix(std::uint32_t value) {
    const std::uint32_t x = (value ^ 0x00c0ffee) * 0x9e3779b1u;
    return (x << 13) | (x >> 19);
}

EntryReport run_entry_probe(std::uint32_t seed) {
    pe::FileSource file(loader::probe_path(L"xbox_compat_entry_probe.exe").wstring());
    const pe::Image image = pe::read(file);
    if (image.tls) fail("TLS callbacks are not supported by the probe loader");
    loader::MappedImage mapped(image, file);
    const std::size_t marker = find_unique(mapped.bytes(), kEntryMarker, "entry probe");
    const HostImport host{kEntryLibrary, kEntryImport, reinterpret_cast<std::uintptr_t>(&probe_host_mix)};
    const std::size_t imports = mapped.bind_all(image, std::span(&host, 1));
    const auto loaded = mapped.seal(image);

    t_mix_calls.clear();
    const std::uint32_t result = reinterpret_cast<ProbeEntry>(loaded->entry_address())(seed);
    EntryReport report{loaded->base(), loaded->entry(), marker, imports, std::move(t_mix_calls), result,
                       mix(mix(seed)) ^ 0x5a5a5a5a};
    t_mix_calls.clear();

    const std::uintptr_t marker_address = static_cast<std::uintptr_t>(report.base) + marker;
    const bool all_marker = std::all_of(report.calls.begin(), report.calls.end(),
                                        [&](std::uintptr_t a) { return a == marker_address; });
    if (report.calls.size() != 2 || !all_marker)
        fail(std::format("entry probe made {} host calls; expected 2 with marker 0x{:x}", report.calls.size(),
                         marker_address));
    if (report.result != report.expected)
        fail(std::format("entry probe returned 0x{:08x}; expected 0x{:08x}", report.result, report.expected));
    return report;
}

TlsReport run_tls_probe() {
    pe::FileSource file(loader::probe_path(L"xbox_compat_tls_probe.exe").wstring());
    const pe::Image image = pe::read(file);
    loader::MappedImage mapped(image, file);
    mapped.bind_all(image, {});
    auto tls = mapped.prepare_tls(image);
    if (!tls) fail("TLS probe has no TLS directory");
    const std::uint32_t index = tls->carrier.index();
    const std::size_t callbacks = tls->layout.callbacks.size();
    auto loaded = mapped.seal(image);
    loaded->tls() = std::move(tls);
    loaded->attach_tls();

    const auto entry = reinterpret_cast<ProbeEntry>(loaded->entry_address());
    TlsReport report{};
    report.index = index;
    report.callbacks = callbacks;
    report.main[0] = entry(0);
    report.main[1] = entry(0);
    report.main_attached = entry(1);
    std::thread([&] {
        report.thread_counter = entry(0);
        report.thread_attached = entry(1);
    }).join();
    report.process_attaches = entry(2);
    report.main[2] = entry(0);
    report.thread_detaches = entry(3);

    const std::uint32_t start = kTlsCounterStart;
    if (report.main[0] != start + 1 || report.main[1] != start + 2 || report.main[2] != start + 3 ||
        report.main_attached != 0)
        fail(std::format("TLS probe main thread saw counters [{:x}, {:x}, {:x}], attached {}; new thread 0x{:x}, "
                         "attached {}",
                         report.main[0], report.main[1], report.main[2], report.main_attached, report.thread_counter,
                         report.thread_attached));
    if (report.thread_counter != start + 1 || report.thread_attached != 1)
        fail(std::format("TLS probe new thread saw counter 0x{:x}, attached {}", report.thread_counter,
                         report.thread_attached));
    if (report.process_attaches != 1 || report.thread_detaches == 0)
        fail(std::format("TLS probe saw {} process attaches and {} thread detaches", report.process_attaches,
                         report.thread_detaches));
    return report;
}

}  // namespace xc::probes

namespace xc::loader {

void smoke() {
    pe::FileSource file(probe_path(L"xbox_compat_relocation_probe.exe").wstring());
    const pe::Image image = pe::read(file);
    MappedImage mapped(image, file);

    // Read the rebased pointer as an integer and translate it back to an RVA,
    // checking the target without dereferencing an address from the file.
    std::optional<std::pair<std::size_t, std::size_t>> hit;
    for (std::size_t slot : mapped.fixups()) {
        const std::uint64_t pointer = read64(mapped.bytes().data() + slot);
        if (pointer < mapped.base()) continue;
        const std::uint64_t rva = pointer - mapped.base();
        if (rva + 16 > mapped.bytes().size()) continue;
        if (std::memcmp(mapped.bytes().data() + rva, "XC_RVA_PROBE_v1!", 16) == 0) {
            hit = {slot, static_cast<std::size_t>(rva)};
            break;
        }
    }
    if (!hit) fail("no rebased pointer resolves to the probe marker");
    const auto [slot, target] = *hit;

    // The same slot on disk must point to the marker at the preferred base.
    const auto source = image.file_offset(static_cast<std::uint32_t>(slot), 8);
    if (!source) fail("probe pointer has no backing bytes on disk");
    std::uint8_t original[8];
    file.read_at(*source, original);
    if (mapped.base() == image.image_base || read64(original) != image.image_base + target)
        fail("probe pointer did not change from its preferred image address");

    println("Mapped x64 probe: {} sections, {} DIR64 fixups", image.sections.size(), mapped.fixups().size());
    println("Preferred base: 0x{:x}; buffer base: 0x{:x}", image.image_base, mapped.base());
    println("Verified pointer at RVA 0x{:x} still resolves to marker at RVA 0x{:x}", slot, target);
    const auto host = reinterpret_cast<std::uint64_t>(&probes::probe_host_clear);
    const std::size_t bound = mapped.bind_named(image, probes::kProbeLibrary, probes::kProbeImport, host);
    if (read64(mapped.bytes().data() + bound) != host) fail("mapped import slot does not contain the host address");
    println("Bound {}!{} at import address RVA 0x{:x}", probes::kProbeLibrary, probes::kProbeImport, bound);

    const auto report = probes::run_entry_probe(probes::kEntrySeed);
    println("Entered x64 probe at 0x{:x} + entry RVA 0x{:x}; bound {} import ({}!{})", report.base, report.entry,
            report.imports, probes::kEntryLibrary, probes::kEntryImport);
    println("Probe made {} host calls with relocated marker 0x{:x} (RVA 0x{:x})", report.calls.size(), report.calls[0],
            report.marker);
    println("Probe returned 0x{:08x} for seed 0x{:08x}; expected 0x{:08x}", report.result, probes::kEntrySeed,
            report.expected);

    const auto tls = probes::run_tls_probe();
    println("TLS probe: carrier index {}, {} callback, {} process attach", tls.index, tls.callbacks,
            tls.process_attaches);
    println("Existing thread counted 0x{:x} -> 0x{:x} -> 0x{:x}; new thread started at 0x{:x} after its attach "
            "callback",
            tls.main[0], tls.main[1], tls.main[2], tls.thread_counter);
    println("Thread detach callbacks seen: {}", tls.thread_detaches);
}

}  // namespace xc::loader
