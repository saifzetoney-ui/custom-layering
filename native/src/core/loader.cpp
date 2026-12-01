#include "core/loader.h"

#include "core/apu.h"
#include "core/dsp.h"
#include "core/bink.h"
#include "core/crash.h"
#include "core/d3d12x.h"
#include "core/dstorage.h"
#include "core/guard.h"
#include "core/config.h"
#include "core/text.h"
#include "core/xmem.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <thread>

namespace xc::loader {

namespace {

constexpr std::size_t kMaxImageSize = 256u * 1024 * 1024;
constexpr std::size_t kMaxRelocations = 1'000'000;
constexpr std::uint16_t kDir64 = 10;
constexpr std::uint16_t kAbsolute = 0;
constexpr std::size_t kPage = 4096;
constexpr std::uint32_t kScnExecute = 0x2000'0000;
constexpr std::uint32_t kScnWrite = 0x8000'0000;

std::size_t round_up(std::size_t value, std::size_t to) { return (value + to - 1) / to * to; }

std::optional<std::size_t> file_backed_offset(const pe::Image& image, std::uint32_t address, std::size_t size) {
    const std::size_t start = address, end = start + size;
    for (const pe::Section& section : image.sections)
        if (start >= section.address && end <= std::size_t{section.address} + section.raw_size) return start;
    return std::nullopt;
}

std::pair<std::size_t, std::size_t> backed_range(const pe::Image& image, std::uint32_t address, std::uint32_t size) {
    if (address > UINT32_MAX - size) fail("relocation directory address overflow");
    const std::uint32_t end = address + size;
    const bool backed = std::any_of(image.sections.begin(), image.sections.end(), [&](const pe::Section& s) {
        return address >= s.address && end <= s.address + s.raw_size;
    });
    if (size < 8 || address % 4 != 0 || !backed) fail("relocation directory is outside file-backed section data");
    return {address, end};
}

std::vector<std::size_t> fixup_slots(const pe::Image& image, std::pair<std::size_t, std::size_t> directory,
                                     std::span<const std::uint8_t> bytes) {
    std::span<const std::uint8_t> table = bytes.subspan(directory.first, directory.second - directory.first);
    std::vector<std::size_t> fixups;
    while (!table.empty()) {
        if (table.size() < 8) fail("truncated relocation block header");
        const std::uint32_t page = read32(table.data());
        const std::size_t size = read32(table.data() + 4);
        if (page % 4096 != 0 || size < 8 || size % 4 != 0 || size > table.size())
            fail("invalid relocation block page or size");
        for (std::size_t at = 8; at + 2 <= size; at += 2) {
            const std::uint16_t entry = read16(table.data() + at);
            const std::uint16_t kind = entry >> 12;
            if (kind == kAbsolute) continue;
            if (kind != kDir64) fail(std::format("unsupported x64 relocation type {}", kind));
            const std::size_t slot = std::size_t{page} + (entry & 0x0fff), end = slot + 8;
            const bool in_section = std::any_of(image.sections.begin(), image.sections.end(), [&](const pe::Section& s) {
                return slot >= s.address && end <= std::size_t{s.address} + s.mapped_size();
            });
            if (!in_section || (slot < directory.second && end > directory.first))
                fail("relocation slot is outside its section or overlaps the relocation table");
            if (fixups.size() == kMaxRelocations) fail("too many base relocations");
            fixups.push_back(slot);
        }
        table = table.subspan(size);
    }
    std::sort(fixups.begin(), fixups.end());
    for (std::size_t i = 1; i < fixups.size(); ++i)
        if (fixups[i - 1] + 8 > fixups[i]) fail("overlapping relocation slots");
    return fixups;
}

std::optional<HMODULE> load_system_library(const std::string& name) {
    // System32 and API-set resolution only, never the game folder or cwd.
    HMODULE module = LoadLibraryExW(widen(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return std::nullopt;
    return module;
}

std::optional<std::uintptr_t> system_export(HMODULE module, const pe::Symbol& symbol) {
    FARPROC procedure;
    if (const auto* name = std::get_if<std::string>(&symbol))
        procedure = GetProcAddress(module, name->c_str());
    else
        procedure = GetProcAddress(module, MAKEINTRESOURCEA(std::get<pe::Ordinal>(symbol).value));
    if (!procedure) return std::nullopt;
    return reinterpret_cast<std::uintptr_t>(procedure);
}

}  // namespace

// ---- Region -----------------------------------------------------------------

Region::Region(std::size_t len)
    : base_(static_cast<std::uint8_t*>(VirtualAlloc(nullptr, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))),
      len_(len) {
    if (!base_) fail_last_error("allocating image pages");
}

Region::~Region() { VirtualFree(base_, 0, MEM_RELEASE); }

void Region::protect(std::size_t start, std::size_t end, std::uint32_t protection) const {
    DWORD old = 0;
    if (!VirtualProtect(base_ + start, end - start, protection, &old)) fail_last_error("setting section protection");
}

// ---- MappedImage --------------------------------------------------------------

MappedImage::MappedImage(const pe::Image& image, pe::Source& source) {
    if (image.machine != 0x8664 || !image.is_pe32_plus) fail("the mapper requires an x64 PE32+ image");
    const std::size_t size = image.image_size;
    if (size > kMaxImageSize || image.image_base > UINT64_MAX - size) fail("invalid or oversized image address range");
    bytes_ = std::make_unique<Region>(size);
    source.read_at(0, bytes_->bytes().first(image.headers_size));
    for (const pe::Section& section : image.sections)
        if (section.raw_size != 0)
            source.read_at(section.raw_offset, bytes_->bytes().subspan(section.address, section.raw_size));

    const std::int64_t delta = static_cast<std::int64_t>(base() - image.image_base);
    if (delta != 0) {
        if (!image.relocations) fail("image moved but has no relocation directory");
        const auto directory = backed_range(image, image.relocations->first, image.relocations->second);
        fixups_ = fixup_slots(image, directory, bytes_->bytes());
        for (std::size_t slot : fixups_) {
            std::uint8_t* field = bytes_->data() + slot;
            write64(field, read64(field) + static_cast<std::uint64_t>(delta));
        }
    }
}

std::pair<std::size_t, std::uint64_t> MappedImage::unbound_slot(const pe::Image& image, const pe::Library& library,
                                                                std::size_t index) const {
    const std::size_t slot = import_slot(image, library.address_table, index);
    const std::size_t lookup = import_slot(image, library.lookup_table, index);
    const std::uint64_t value = read64(bytes_->data() + lookup);
    if (value == 0 || read64(bytes_->data() + slot) != value) fail("import slot does not match its unbound name");
    return {slot, value};
}

std::size_t MappedImage::bind_all(const pe::Image& image, std::span<const HostImport> hosts) {
    std::size_t bound = 0;
    for (const pe::Library& library : image.imports) {
        for (const pe::Symbol& symbol : library.symbols) {
            const auto* name = std::get_if<std::string>(&symbol);
            if (!name) fail(std::format("unresolved ordinal import from {}", library.name));
            const auto host = std::find_if(hosts.begin(), hosts.end(), [&](const HostImport& h) {
                return iequals(h.library, library.name) && *name == h.name;
            });
            if (host == hosts.end()) fail(std::format("unresolved import {}!{}", library.name, *name));
            bind_named(image, library.name, host->name, host->address);
            ++bound;
        }
    }
    return bound;
}

std::vector<LibraryReport> MappedImage::bind_imports(const pe::Image& image, std::span<const HostImport> hosts) {
    std::vector<LibraryReport> reports;
    reports.reserve(image.imports.size());
    std::vector<std::size_t> trapped_slots;
    std::vector<std::string> trapped_names;
    for (const pe::Library& library : image.imports) {
        const auto module = load_system_library(library.name);
        LibraryReport report{library.name, module.has_value(), 0, 0, {}};
        for (std::size_t index = 0; index < library.symbols.size(); ++index) {
            const pe::Symbol& symbol = library.symbols[index];
            const std::size_t slot = unbound_slot(image, library, index).first;
            const auto* name = std::get_if<std::string>(&symbol);
            const auto host = std::find_if(hosts.begin(), hosts.end(), [&](const HostImport& h) {
                return iequals(h.library, library.name) && name && *name == h.name;
            });
            std::uintptr_t address;
            if (host != hosts.end()) {
                ++report.hosted;
                address = host->address;
            } else if (auto found = module ? system_export(*module, symbol) : std::nullopt) {
                ++report.resolved;
                address = *found;
            } else {
                const std::string text = pe::symbol_text(symbol);
                trapped_slots.push_back(slot);
                trapped_names.push_back(std::format("{}!{}", library.name, text));
                report.missing.push_back(text);
                continue;
            }
            write64(bytes_->data() + slot, address);
        }
        reports.push_back(std::move(report));
    }
    if (!trapped_slots.empty()) {
        const traps::ImageInfo info{static_cast<std::uintptr_t>(base()), bytes_->size(), image.image_base};
        std::vector<std::uintptr_t> addresses;
        traps_.emplace(traps::build(std::move(trapped_names), info, addresses));
        for (std::size_t i = 0; i < trapped_slots.size(); ++i) write64(bytes_->data() + trapped_slots[i], addresses[i]);
    }
    return reports;
}

std::size_t MappedImage::bind_named(const pe::Image& image, std::string_view library_name, std::string_view import_name,
                                    std::uint64_t address) {
    const pe::Library* found_library = nullptr;
    std::size_t found_index = 0;
    for (const pe::Library& library : image.imports) {
        if (!iequals(library.name, library_name)) continue;
        for (std::size_t i = 0; i < library.symbols.size(); ++i) {
            const auto* name = std::get_if<std::string>(&library.symbols[i]);
            if (!name || *name != import_name) continue;
            if (found_library) fail(std::format("named import {} is ambiguous", import_name));
            found_library = &library;
            found_index = i;
        }
    }
    if (!found_library) fail(std::format("named import {} is missing", import_name));

    const auto [slot, value] = unbound_slot(image, *found_library, found_index);
    if (value == 0 || value > 0x7fff'ffff) fail("import has an invalid name RVA");
    const std::size_t name_size = 2 + import_name.size() + 1;
    const auto name_offset = file_backed_offset(image, static_cast<std::uint32_t>(value), name_size);
    if (!name_offset) fail("import name is outside file-backed sections");
    const std::uint8_t* name = bytes_->data() + *name_offset + 2;
    if (std::memcmp(name, import_name.data(), import_name.size()) != 0 || name[import_name.size()] != 0)
        fail("import slot does not match its unbound name");
    write64(bytes_->data() + slot, address);
    return slot;
}

std::optional<ImageTls> MappedImage::prepare_tls(const pe::Image& image) {
    auto layout = tls::Layout::read(image, bytes_->bytes(), base());
    if (!layout) return std::nullopt;
    auto carrier = tls::Carrier::load(bytes_->bytes().subspan(layout->template_start, layout->template_size()),
                                      layout->zero_fill);
    const std::uint32_t index = carrier.index();
    std::memcpy(bytes_->data() + layout->index, &index, 4);
    return ImageTls{std::move(*layout), std::move(carrier)};
}

std::unique_ptr<LoadedImage> MappedImage::seal(const pe::Image& image) {
    const std::uint32_t entry = image.entry;
    const bool in_code = std::any_of(image.sections.begin(), image.sections.end(), [&](const pe::Section& s) {
        return (s.characteristics & kScnExecute) && entry >= s.address && entry < s.address + s.virtual_size;
    });
    if (entry == 0 || !in_code) fail("entry point is outside executable section data");

    const std::size_t limit = round_up(bytes_->size(), kPage);
    bytes_->protect(0, limit, PAGE_READONLY);
    for (const pe::Section& section : image.sections) {
        if (section.mapped_size() == 0) continue;
        const std::size_t start = section.address;
        if (start % kPage != 0) fail("section is not page-aligned");
        const bool execute = section.characteristics & kScnExecute, write = section.characteristics & kScnWrite;
        if (execute && write) fail("writable executable section");
        const DWORD protection = execute ? PAGE_EXECUTE_READ : write ? PAGE_READWRITE : PAGE_READONLY;
        const std::size_t end = std::min(round_up(start + section.mapped_size(), kPage), limit);
        bytes_->protect(start, end, protection);
    }
    FlushInstructionCache(GetCurrentProcess(), bytes_->data(), bytes_->size());

    std::unique_ptr<LoadedImage> loaded(new LoadedImage());
    loaded->entry_ = entry;
    loaded->bytes_ = std::move(bytes_);
    loaded->traps_ = std::move(traps_);
    if (image.exceptions) {
        const auto [address, size] = *image.exceptions;
        const auto [start, end] = backed_range(image, address, size);
        if (address % 4 != 0 || (end - start) % sizeof(RUNTIME_FUNCTION) != 0) fail("malformed exception directory");
        auto* table = reinterpret_cast<RUNTIME_FUNCTION*>(loaded->bytes_->data() + start);
        const DWORD count = static_cast<DWORD>((end - start) / sizeof(RUNTIME_FUNCTION));
        if (!RtlAddFunctionTable(table, count, loaded->base()))
            fail("RtlAddFunctionTable rejected the exception directory");
        loaded->function_table_ = table;
        loaded->functions_ = count;
    }
    return loaded;
}

// ---- LoadedImage --------------------------------------------------------------

LoadedImage::~LoadedImage() {
    // Unload the carrier first: process detach may still run image callbacks,
    // which need the code mapped and the unwind table live.
    tls_.reset();
    if (function_table_) RtlDeleteFunctionTable(static_cast<RUNTIME_FUNCTION*>(function_table_));
}

void LoadedImage::attach_tls() {
    if (tls_) tls_->carrier.attach(static_cast<std::uintptr_t>(base()), tls_->layout.callbacks);
}

// ---- Free functions -----------------------------------------------------------

std::size_t import_slot(const pe::Image& image, std::uint32_t table, std::size_t index) {
    const std::uint64_t address = std::uint64_t{table} + std::uint64_t{index} * 8;
    if (address > UINT32_MAX || address % 8 != 0) fail("invalid x64 import slot address");
    const auto offset = file_backed_offset(image, static_cast<std::uint32_t>(address), 8);
    if (!offset) fail("import slot is outside file-backed sections");
    return *offset;
}

std::vector<HostImport> host_imports() {
    std::vector<HostImport> hosts = process::imports();
    const auto guard_hosts = guard::imports();
    hosts.insert(hosts.end(), guard_hosts.begin(), guard_hosts.end());
    const auto xmem_hosts = xmem::imports();
    hosts.insert(hosts.end(), xmem_hosts.begin(), xmem_hosts.end());
    const auto d3d12_hosts = d3d12x::imports();
    hosts.insert(hosts.end(), d3d12_hosts.begin(), d3d12_hosts.end());
    const auto dstorage_hosts = dstorage::imports();
    hosts.insert(hosts.end(), dstorage_hosts.begin(), dstorage_hosts.end());
    const auto bink_hosts = bink::imports();
    hosts.insert(hosts.end(), bink_hosts.begin(), bink_hosts.end());
    const auto audio_hosts = apu::imports();
    hosts.insert(hosts.end(), audio_hosts.begin(), audio_hosts.end());
    const auto dsp_hosts = dsp::imports();
    hosts.insert(hosts.end(), dsp_hosts.begin(), dsp_hosts.end());
    return hosts;
}

std::pair<pe::Image, std::unique_ptr<LoadedImage>> prepare_game(const std::filesystem::path& path, bool list_missing) {
    pe::Image image;
    std::optional<MappedImage> mapped;
    {
        pe::FileSource file(path.wstring());
        image = pe::read(file);
        mapped.emplace(image, file);
    }
    println("File: {}", narrow(path.wstring()));
    println("Mapped {} MiB at 0x{:x} (preferred 0x{:x}); applied {} DIR64 fixups", image.image_size >> 20,
            mapped->base(), image.image_base, mapped->fixups().size());
    auto tls = mapped->prepare_tls(image);
    if (tls) {
        std::string alignment;
        if (auto align = tls->layout.alignment()) {
            alignment = *align > 16 ? std::format("; requests {}-byte alignment, blocks are 16-byte aligned", *align)
                                    : std::format("; {}-byte alignment", *align);
        }
        println("TLS: {} byte template + {} zero fill carried at index {}; {} callbacks (not run){}",
                tls->layout.template_size(), tls->layout.zero_fill, tls->carrier.index(), tls->layout.callbacks.size(),
                alignment);
    } else {
        println("TLS: none");
    }

    const std::vector<HostImport> hosts = host_imports();
    const auto reports = mapped->bind_imports(image, hosts);
    std::size_t total = 0, hosted = 0, resolved = 0, unresolved = 0;
    for (const pe::Library& library : image.imports) total += library.symbols.size();
    for (const LibraryReport& report : reports) {
        hosted += report.hosted;
        resolved += report.resolved;
        unresolved += !report.missing.empty();
    }
    println("Imports: {} total; {} host, {} System32, {} unresolved across {} libraries", total, hosted, resolved,
            total - hosted - resolved, unresolved);
    for (const LibraryReport& report : reports)
        if (report.hosted != 0)
            println("  {} ({} of {} from host)", report.name, report.hosted,
                    report.hosted + report.resolved + report.missing.size());
    for (const LibraryReport& report : reports) {
        if (report.missing.empty()) continue;
        println("  {} ({}, {} of {} missing)", report.name, report.loaded ? "partial" : "not on Windows",
                report.missing.size(), report.missing.size() + report.resolved + report.hosted);
        if (list_missing)
            for (const std::string& name : report.missing) println("    {}", name);
    }

    auto loaded = mapped->seal(image);
    loaded->tls() = std::move(tls);
    println("Sealed {} sections; registered {} unwind entries; entry RVA 0x{:x}", image.sections.size(),
            loaded->functions(), loaded->entry());
    return {std::move(image), std::move(loaded)};
}

void dry_run(const std::filesystem::path& path) {
    prepare_game(path, true);
    println("Entry point and TLS callbacks not called.");
}

std::uint32_t run(const std::filesystem::path& path, const std::filesystem::path& directory) {
    auto [image, loaded] = prepare_game(path, false);
    if (auto& tls = loaded->tls()) {
        if (tls->carrier.index() != 0) {
            std::string holders;
            for (const auto& [name, index] : tls::static_tls_modules())
                holders += std::format("{}{}={}", holders.empty() ? "" : ", ", name, index);
            fail(std::format("the game's TLS has index {}; EXE code needs index 0. Static TLS: {}",
                             tls->carrier.index(), holders));
        }
        println("TLS: game template written to the launcher's index-0 carrier");
    }
    std::filesystem::create_directories(directory);
    process::set_game(static_cast<std::uintptr_t>(loaded->base()), std::filesystem::absolute(path),
                      std::filesystem::absolute(directory));
    std::filesystem::current_path(directory);
    wchar_t stop[2];
    const bool legacy_stop = GetEnvironmentVariableW(L"XBOX_COMPAT_STOP_ON_ASSERT", stop, 2) != 0 ||
                             GetLastError() != ERROR_ENVVAR_NOT_FOUND;
    const bool continue_asserts = !config::get_bool("Debug", "StopOnAssert", legacy_stop);
    config::log_overrides();
    crash::install(static_cast<std::uintptr_t>(loaded->base()), image.image_size, image.image_base, continue_asserts);

    const std::size_t stack = static_cast<std::size_t>(std::clamp<std::uint64_t>(image.stack_reserve, 1u << 20, 1u << 30));
    println("Working directory: {}", narrow(directory.wstring()));
    println("Starting game thread with a {} KiB stack", stack >> 10);
    // The image must outlive every thread the game starts: never unmapped.
    LoadedImage* game = loaded.release();
    struct Start {
        LoadedImage* game;
        std::uint32_t code;
    } start{game, 0};
    const auto body = [](void* parameter) -> DWORD {
        auto* start = static_cast<Start*>(parameter);
        start->game->attach_tls();
        println("TLS callbacks returned; calling entry point");
        start->code = reinterpret_cast<std::uint32_t(__stdcall*)()>(start->game->entry_address())();
        return 0;
    };
    HANDLE thread = CreateThread(nullptr, stack, body, &start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) fail_last_error("starting the game thread");
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    println("Entry point returned {} (0x{:x})", start.code, start.code);
    return start.code;
}

std::filesystem::path probe_path(const wchar_t* name) { return std::filesystem::path(tls::module_folder()) / name; }

}  // namespace xc::loader
