// Read-only PE metadata for planning the loader. Port of src/pe.rs.
#pragma once

#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace xc::pe {

struct Section {
    std::string name;
    std::uint32_t address = 0;
    std::uint32_t virtual_size = 0;
    std::uint32_t raw_offset = 0;
    std::uint32_t raw_size = 0;
    std::uint32_t characteristics = 0;

    std::uint32_t mapped_size() const { return virtual_size > raw_size ? virtual_size : raw_size; }
    bool overlaps(const Section& other) const;
};

struct Ordinal {
    std::uint16_t value = 0;
};
using Symbol = std::variant<std::string, Ordinal>;
std::string symbol_text(const Symbol& symbol);  // name, or "#ordinal"

struct Library {
    std::string name;
    std::uint32_t address_table = 0;
    std::uint32_t lookup_table = 0;
    std::vector<Symbol> symbols;
};

using Directory = std::optional<std::pair<std::uint32_t, std::uint32_t>>;  // (rva, size)

struct Image {
    std::uint16_t machine = 0;
    bool is_pe32_plus = false;
    std::uint32_t entry = 0;
    std::uint32_t image_size = 0;
    std::uint64_t image_base = 0;
    std::uint32_t headers_size = 0;
    std::uint64_t stack_reserve = 0;  // SizeOfStackReserve: the main thread's stack size
    Directory relocations;
    Directory tls;
    Directory exceptions;
    std::vector<Section> sections;
    std::vector<Library> imports;

    // File offset of `size` bytes at `address`, if one section's raw data holds them all.
    std::optional<std::uint64_t> file_offset(std::uint32_t address, std::uint32_t size) const;
};

// Random-access byte source: a file or a buffer.
class Source {
public:
    virtual ~Source() = default;
    virtual std::uint64_t size() = 0;
    // Reads exactly out.size() bytes at offset or throws.
    virtual void read_at(std::uint64_t offset, std::span<std::uint8_t> out) = 0;
};

class FileSource final : public Source {
public:
    explicit FileSource(const std::wstring& path);
    ~FileSource() override;
    FileSource(const FileSource&) = delete;
    FileSource& operator=(const FileSource&) = delete;
    std::uint64_t size() override;
    void read_at(std::uint64_t offset, std::span<std::uint8_t> out) override;

private:
    void* handle_;
};

class BufferSource final : public Source {
public:
    explicit BufferSource(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}
    std::uint64_t size() override { return bytes_.size(); }
    void read_at(std::uint64_t offset, std::span<std::uint8_t> out) override;

private:
    std::span<const std::uint8_t> bytes_;
};

Image read(Source& source);

}  // namespace xc::pe
