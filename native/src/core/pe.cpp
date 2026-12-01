#include "core/pe.h"

#include "core/text.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace xc::pe {

namespace {

constexpr std::uint32_t kImportDescriptorSize = 20;
constexpr size_t kMaxImports = 65'536;
constexpr size_t kMaxLibraries = 4'096;
constexpr size_t kMaxName = 4'096;

template <size_t N>
std::array<std::uint8_t, N> read_array(Source& source, std::uint64_t offset) {
    std::array<std::uint8_t, N> bytes{};
    source.read_at(offset, bytes);
    return bytes;
}

std::uint32_t add_rva(std::uint32_t address, std::uint32_t offset) {
    if (address > UINT32_MAX - offset) fail("RVA overflow");
    return address + offset;
}

class ImportReader {
public:
    ImportReader(Source& source, const std::vector<Section>& sections, std::uint32_t headers_size,
                 bool is_pe32_plus)
        : source_(source), sections_(sections), headers_size_(headers_size), pe32_plus_(is_pe32_plus) {}

    std::vector<Library> libraries(std::uint32_t address, std::uint32_t size) {
        std::vector<Library> libraries;
        size_t remaining = kMaxImports;
        for (std::uint32_t index = 0; index < size / kImportDescriptorSize; ++index) {
            const auto descriptor = read<20>(add_rva(address, index * kImportDescriptorSize));
            if (std::all_of(descriptor.begin(), descriptor.end(), [](std::uint8_t b) { return b == 0; }))
                return libraries;
            if (libraries.size() == kMaxLibraries) fail("too many imported libraries");
            const std::uint32_t lookup = read32(&descriptor[0]);
            const std::uint32_t name = read32(&descriptor[12]);
            const std::uint32_t address_table = read32(&descriptor[16]);
            if (name == 0 || address_table == 0) fail("import descriptor is missing its name or address table");
            const std::uint32_t lookup_table = lookup == 0 ? address_table : lookup;
            Library library;
            library.name = this->name(name);
            library.address_table = address_table;
            library.lookup_table = lookup_table;
            library.symbols = symbols(lookup_table, remaining);
            libraries.push_back(std::move(library));
        }
        fail("unterminated import directory");
    }

private:
    std::vector<Symbol> symbols(std::uint32_t address, size_t& remaining) {
        const std::uint32_t width = pe32_plus_ ? 8 : 4;
        const std::uint64_t flag = pe32_plus_ ? (1ull << 63) : (1ull << 31);
        std::vector<Symbol> symbols;
        for (;;) {
            std::uint64_t value;
            if (pe32_plus_) {
                const auto bytes = read<8>(address);
                value = read64(bytes.data());
            } else {
                const auto bytes = read<4>(address);
                value = read32(bytes.data());
            }
            if (value == 0) return symbols;
            if (remaining == 0) fail("too many imported symbols");
            --remaining;
            if (value & flag) {
                if (value & ~(flag | 0xffffull)) fail("invalid ordinal import");
                symbols.emplace_back(Ordinal{static_cast<std::uint16_t>(value)});
            } else {
                if (value > 0x7fff'ffff) fail("invalid import name address");
                // A named import starts with a two-byte export lookup hint.
                read<2>(static_cast<std::uint32_t>(value));
                symbols.emplace_back(name(add_rva(static_cast<std::uint32_t>(value), 2)));
            }
            address = add_rva(address, width);
        }
    }

    template <size_t N>
    std::array<std::uint8_t, N> read(std::uint32_t address) {
        const auto [offset, available] = file_range(address);
        if (N > available) fail("import entry crosses the end of its file region");
        return read_array<N>(source_, offset);
    }

    std::string name(std::uint32_t address) {
        const auto [offset, available] = file_range(address);
        std::string name;
        size_t unread = std::min<size_t>(available, kMaxName);
        std::uint64_t at = offset;
        while (unread != 0) {
            std::array<std::uint8_t, 128> buffer{};
            const size_t size = std::min(unread, buffer.size());
            source_.read_at(at, std::span(buffer.data(), size));
            at += size;
            const auto end = std::find(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(size), 0);
            name.append(buffer.begin(), end);
            if (end != buffer.begin() + static_cast<std::ptrdiff_t>(size)) {
                const bool graphic = std::all_of(name.begin(), name.end(), [](char c) { return c > ' ' && c < 0x7f; });
                if (!name.empty() && graphic) return name;
                fail("invalid characters in import name");
            }
            unread -= size;
        }
        fail("unterminated or oversized import name");
    }

    std::pair<std::uint64_t, std::uint32_t> file_range(std::uint32_t address) const {
        if (address < headers_size_) return {address, headers_size_ - address};
        for (const Section& section : sections_) {
            if (address >= section.address) {
                const std::uint32_t delta = address - section.address;
                if (delta < section.raw_size)
                    return {static_cast<std::uint64_t>(section.raw_offset) + delta, section.raw_size - delta};
            }
        }
        fail(std::format("import RVA 0x{:x} has no file data", address));
    }

    Source& source_;
    const std::vector<Section>& sections_;
    std::uint32_t headers_size_;
    bool pe32_plus_;
};

}  // namespace

std::string symbol_text(const Symbol& symbol) {
    if (const auto* name = std::get_if<std::string>(&symbol)) return *name;
    return std::format("#{}", std::get<Ordinal>(symbol).value);
}

bool Section::overlaps(const Section& other) const {
    return other.mapped_size() != 0 && address < other.address + other.mapped_size() &&
           other.address < address + mapped_size();
}

std::optional<std::uint64_t> Image::file_offset(std::uint32_t address, std::uint32_t size) const {
    if (address > UINT32_MAX - size) return std::nullopt;
    const std::uint32_t end = address + size;
    for (const Section& section : sections)
        if (address >= section.address && end <= section.address + section.raw_size)
            return static_cast<std::uint64_t>(section.raw_offset) + (address - section.address);
    return std::nullopt;
}

FileSource::FileSource(const std::wstring& path)
    : handle_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr)) {
    if (handle_ == INVALID_HANDLE_VALUE) fail_last_error(std::format("opening {}", narrow(path)));
}

FileSource::~FileSource() { CloseHandle(handle_); }

std::uint64_t FileSource::size() {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle_, &size)) fail_last_error("reading file size");
    return static_cast<std::uint64_t>(size.QuadPart);
}

void FileSource::read_at(std::uint64_t offset, std::span<std::uint8_t> out) {
    size_t done = 0;
    while (done < out.size()) {
        OVERLAPPED overlapped{};
        const std::uint64_t at = offset + done;
        overlapped.Offset = static_cast<DWORD>(at);
        overlapped.OffsetHigh = static_cast<DWORD>(at >> 32);
        const DWORD want = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1u << 30));
        DWORD got = 0;
        if (!ReadFile(handle_, out.data() + done, want, &got, &overlapped)) {
            if (GetLastError() == ERROR_HANDLE_EOF) fail("failed to fill whole buffer");
            fail_last_error("reading file");
        }
        if (got == 0) fail("failed to fill whole buffer");
        done += got;
    }
}

void BufferSource::read_at(std::uint64_t offset, std::span<std::uint8_t> out) {
    if (offset > bytes_.size() || out.size() > bytes_.size() - offset) fail("failed to fill whole buffer");
    std::memcpy(out.data(), bytes_.data() + offset, out.size());
}

Image read(Source& source) {
    const std::uint64_t file_size = source.size();
    const auto dos = read_array<64>(source, 0);
    if (dos[0] != 'M' || dos[1] != 'Z') fail("missing DOS signature");
    const std::uint64_t pe_offset = read32(&dos[60]);
    const auto coff = read_array<24>(source, pe_offset);
    if (std::memcmp(coff.data(), "PE\0\0", 4) != 0) fail("missing PE signature");

    Image image;
    image.machine = read16(&coff[4]);
    const std::uint16_t section_count = read16(&coff[6]);
    if (section_count < 1 || section_count > 96) fail("section count outside the Windows PE limit");
    const size_t optional_size = read16(&coff[20]);
    std::vector<std::uint8_t> optional(optional_size);
    source.read_at(pe_offset + 24, optional);
    if (optional.size() < 2) fail("missing optional header");
    size_t directory_offset;
    switch (read16(optional.data())) {
        case 0x10b: directory_offset = 96; break;
        case 0x20b: directory_offset = 112; break;
        default: fail("unsupported optional header format");
    }
    if (optional.size() < directory_offset) fail("incomplete optional header");
    image.entry = read32(&optional[16]);
    image.image_size = read32(&optional[56]);
    image.headers_size = read32(&optional[60]);
    const std::uint64_t section_table_end = pe_offset + 24 + optional_size + std::uint64_t{section_count} * 40;
    if (section_table_end > image.headers_size || image.headers_size > image.image_size ||
        image.headers_size > file_size || image.entry >= image.image_size)
        fail("invalid image, headers or entry point size");
    const size_t directory_count = read32(&optional[directory_offset - 4]);
    if (directory_count > (optional.size() - directory_offset) / 8)
        fail("data directory count exceeds optional header size");

    std::uint64_t at = pe_offset + 24 + optional_size;
    for (std::uint16_t i = 0; i < section_count; ++i, at += 40) {
        const auto header = read_array<40>(source, at);
        size_t name_size = 0;
        while (name_size < 8 && header[name_size] != 0) ++name_size;
        Section section;
        section.name.assign(reinterpret_cast<const char*>(header.data()), name_size);
        section.virtual_size = read32(&header[8]);
        section.address = read32(&header[12]);
        section.raw_size = read32(&header[16]);
        section.raw_offset = read32(&header[20]);
        section.characteristics = read32(&header[36]);
        if (std::uint64_t{section.address} + section.mapped_size() > image.image_size ||
            (section.raw_size != 0 &&
             (section.raw_offset < image.headers_size ||
              std::uint64_t{section.raw_offset} + section.raw_size > file_size)))
            fail("section extends beyond the image or file");
        if (section.mapped_size() != 0 &&
            (section.address < image.headers_size ||
             std::any_of(image.sections.begin(), image.sections.end(),
                         [&](const Section& other) { return section.overlaps(other); })))
            fail("overlapping virtual sections or headers");
        image.sections.push_back(std::move(section));
    }

    image.is_pe32_plus = directory_offset == 112;
    image.image_base = image.is_pe32_plus ? read64(&optional[24]) : read32(&optional[28]);
    image.stack_reserve = image.is_pe32_plus ? read64(&optional[72]) : read32(&optional[72]);
    const auto directory = [&](size_t index) -> Directory {
        if (directory_count <= index) return std::nullopt;
        const size_t offset = directory_offset + index * 8;
        const std::uint32_t address = read32(&optional[offset]);
        const std::uint32_t size = read32(&optional[offset + 4]);
        if (address == 0 && size == 0) return std::nullopt;
        return std::pair{address, size};
    };
    image.relocations = directory(5);
    image.tls = directory(9);
    image.exceptions = directory(3);
    if (directory_count >= 2) {
        const std::uint32_t address = read32(&optional[directory_offset + 8]);
        const std::uint32_t size = read32(&optional[directory_offset + 12]);
        if (address != 0 || size != 0) {
            if (address == 0 || size < kImportDescriptorSize) fail("incomplete import directory");
            image.imports = ImportReader(source, image.sections, image.headers_size, image.is_pe32_plus)
                                .libraries(address, size);
        }
    }
    return image;
}

}  // namespace xc::pe
