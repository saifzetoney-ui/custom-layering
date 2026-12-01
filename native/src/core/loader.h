// Maps, relocates and binds x64 PE images. Port of src/loader.rs.
//
// Imports bind in order: host table, then the export from a System32 DLL
// (LOAD_LIBRARY_SEARCH_SYSTEM32 only, so DLLs beside the game never load),
// then a named trap. Sealing applies section protections and registers the
// unwind table.
#pragma once

#include "core/pe.h"
#include "core/process.h"
#include "core/tls.h"
#include "core/traps.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace xc::loader {

// Committed, zero-filled pages owned by one mapped image.
class Region {
public:
    explicit Region(std::size_t len);
    ~Region();
    Region(const Region&) = delete;
    Region& operator=(const Region&) = delete;
    std::uint8_t* data() const { return base_; }
    std::size_t size() const { return len_; }
    std::span<std::uint8_t> bytes() const { return {base_, len_}; }
    void protect(std::size_t start, std::size_t end, std::uint32_t protection) const;

private:
    std::uint8_t* base_;
    std::size_t len_;
};

struct LibraryReport {
    std::string name;
    bool loaded = false;
    std::size_t hosted = 0, resolved = 0;
    std::vector<std::string> missing;
};

struct ImageTls {
    tls::Layout layout;
    tls::Carrier carrier;
};

class LoadedImage;

class MappedImage {
public:
    MappedImage(const pe::Image& image, pe::Source& source);
    std::uint64_t base() const { return reinterpret_cast<std::uint64_t>(bytes_->data()); }
    std::span<std::uint8_t> bytes() const { return bytes_->bytes(); }
    const std::vector<std::size_t>& fixups() const { return fixups_; }

    // Binds every import from `hosts`, failing on any it cannot supply.
    std::size_t bind_all(const pe::Image& image, std::span<const HostImport> hosts);
    std::vector<LibraryReport> bind_imports(const pe::Image& image, std::span<const HostImport> hosts);
    std::size_t bind_named(const pe::Image& image, std::string_view library, std::string_view name,
                           std::uint64_t address);
    std::optional<ImageTls> prepare_tls(const pe::Image& image);
    // Applies section protections, checks the entry point, registers unwind data.
    std::unique_ptr<LoadedImage> seal(const pe::Image& image);

private:
    friend class LoadedImage;
    std::pair<std::size_t, std::uint64_t> unbound_slot(const pe::Image& image, const pe::Library& library,
                                                       std::size_t index) const;
    std::unique_ptr<Region> bytes_;
    std::vector<std::size_t> fixups_;
    std::optional<traps::Stubs> traps_;
};

// An image whose pages carry their section protections.
class LoadedImage {
public:
    ~LoadedImage();
    std::uint64_t base() const { return reinterpret_cast<std::uint64_t>(bytes_->data()); }
    std::uintptr_t entry_address() const { return static_cast<std::uintptr_t>(base()) + entry_; }
    std::uint32_t entry() const { return entry_; }
    std::size_t functions() const { return functions_; }
    std::optional<ImageTls>& tls() { return tls_; }
    // Runs TLS callbacks for process attach on this thread and forwards
    // thread attach and detach from then on.
    void attach_tls();

private:
    friend class MappedImage;
    LoadedImage() = default;
    std::optional<ImageTls> tls_;
    std::unique_ptr<Region> bytes_;
    std::optional<traps::Stubs> traps_;
    std::uint32_t entry_ = 0;
    void* function_table_ = nullptr;
    std::size_t functions_ = 0;
};

std::size_t import_slot(const pe::Image& image, std::uint32_t table, std::size_t index);

// Every host import the layer provides.
std::vector<HostImport> host_imports();

// Map, relocate, carry TLS for, bind and seal; print what was done. No game code runs.
std::pair<pe::Image, std::unique_ptr<LoadedImage>> prepare_game(const std::filesystem::path& path, bool list_missing);
void dry_run(const std::filesystem::path& path);
// Inside the launcher process: prepare, then run TLS callbacks and the entry
// point on a thread sized from the PE header. Returns the game's exit code.
std::uint32_t run(const std::filesystem::path& path, const std::filesystem::path& directory);

// Project-built probe paths (next to this module).
std::filesystem::path probe_path(const wchar_t* name);
void smoke();

}  // namespace xc::loader
