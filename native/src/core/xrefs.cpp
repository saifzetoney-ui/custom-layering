#include "core/xrefs.h"

#include "core/text.h"

#include <algorithm>
#include <cstring>

namespace xc::xrefs {

namespace {
constexpr std::uint32_t kScnExecute = 0x2000'0000;
constexpr std::size_t kMaxSitesShown = 8;
}  // namespace

const char* kind_name(Kind kind) {
    switch (kind) {
        case Kind::Call: return "Call";
        case Kind::Jump: return "Jump";
        case Kind::Load: return "Load";
        case Kind::ThunkCall: return "ThunkCall";
    }
    return "?";
}

Found scan(std::span<const std::uint8_t> code, std::uint32_t code_rva,
           const std::unordered_map<std::uint32_t, std::size_t>& slots) {
    Found found;
    // Each candidate is opcode, ModRM with mod=00 rm=101, then disp32.
    for (std::size_t at = 0; at + 5 < code.size(); ++at) {
        const std::uint8_t opcode = code[at], modrm = code[at + 1];
        if ((modrm & 0xc7) != 0x05) continue;
        Kind kind;
        const int reg = (modrm >> 3) & 7;
        if (opcode == 0xff && reg == 2) kind = Kind::Call;
        else if (opcode == 0xff && reg == 4) kind = Kind::Jump;
        else if (opcode == 0x8b) kind = Kind::Load;
        else continue;
        std::int32_t disp;
        std::memcpy(&disp, &code[at + 2], 4);
        const std::int64_t target = std::int64_t{code_rva} + static_cast<std::int64_t>(at) + 6 + disp;
        if (target < 0 || target > UINT32_MAX) continue;
        if (auto it = slots.find(static_cast<std::uint32_t>(target)); it != slots.end())
            found[it->second].push_back({code_rva + static_cast<std::uint32_t>(at), kind});
    }
    return found;
}

Found scan_thunk_calls(std::span<const std::uint8_t> code, std::uint32_t code_rva,
                       const std::unordered_map<std::uint32_t, std::size_t>& thunks) {
    Found found;
    for (std::size_t at = 0; at + 4 < code.size(); ++at) {
        if (code[at] != 0xe8) continue;
        std::int32_t disp;
        std::memcpy(&disp, &code[at + 1], 4);
        const std::int64_t target = std::int64_t{code_rva} + static_cast<std::int64_t>(at) + 5 + disp;
        if (target < 0 || target > UINT32_MAX) continue;
        if (auto it = thunks.find(static_cast<std::uint32_t>(target)); it != thunks.end())
            found[it->second].push_back({code_rva + static_cast<std::uint32_t>(at), Kind::ThunkCall});
    }
    return found;
}

void report(pe::Source& source, const std::string& library) {
    const pe::Image image = pe::read(source);
    std::unordered_map<std::uint32_t, std::size_t> slots;
    std::vector<std::string> names;
    for (const pe::Library& imported : image.imports) {
        if (!iequals(imported.name, library)) continue;
        for (std::size_t index = 0; index < imported.symbols.size(); ++index) {
            slots.emplace(imported.address_table + 8 * static_cast<std::uint32_t>(index), names.size());
            names.push_back(pe::symbol_text(imported.symbols[index]));
        }
    }
    if (names.empty()) fail(std::format("{} is not a static import", library));

    std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>> sections;
    for (const pe::Section& section : image.sections) {
        if (!(section.characteristics & kScnExecute) || section.raw_size == 0) continue;
        std::vector<std::uint8_t> code(std::min(section.raw_size, std::max(section.virtual_size, 1u)));
        source.read_at(section.raw_offset, code);
        sections.emplace_back(section.address, std::move(code));
    }

    Found sites;
    for (const auto& [address, code] : sections)
        for (auto& [slot, found] : scan(code, address, slots))
            sites[slot].insert(sites[slot].end(), found.begin(), found.end());
    // A jump through the slot is an import thunk. Follow direct calls to it.
    std::unordered_map<std::uint32_t, std::size_t> thunks;
    for (const auto& [index, found] : sites)
        for (const Site& site : found)
            if (site.kind == Kind::Jump) thunks.emplace(site.rva, index);
    for (const auto& [address, code] : sections)
        for (auto& [index, found] : scan_thunk_calls(code, address, thunks))
            sites[index].insert(sites[index].end(), found.begin(), found.end());

    println("{}: {} imports", library, names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        const std::vector<Site>& found = sites[index];
        const auto count = [&](Kind kind) {
            return std::count_if(found.begin(), found.end(), [&](const Site& s) { return s.kind == kind; });
        };
        println("  {}: {} calls, {} jumps, {} loads, {} calls through thunks", names[index], count(Kind::Call),
                count(Kind::Jump), count(Kind::Load), count(Kind::ThunkCall));
        for (std::size_t i = 0; i < found.size() && i < kMaxSitesShown; ++i)
            println("    0x{:x} {}", image.image_base + found[i].rva, kind_name(found[i].kind));
    }
}

}  // namespace xc::xrefs
