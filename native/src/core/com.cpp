#include "core/com.h"

#include "core/crash.h"
#include "core/text.h"
#include "core/traps.h"

#include <mutex>
#include <set>

namespace xc::com {

std::string guid_text(const Iid& b) {
    std::uint32_t d1;
    std::uint16_t d2, d3;
    std::memcpy(&d1, b.data(), 4);
    std::memcpy(&d2, b.data() + 4, 2);
    std::memcpy(&d3, b.data() + 6, 2);
    std::string text = std::format("{:08x}-{:04x}-{:04x}-{:02x}{:02x}-", d1, d2, d3, b[8], b[9]);
    for (std::size_t i = 10; i < 16; ++i) text += std::format("{:02x}", b[i]);
    return text;
}

std::optional<Iid> read_iid(const void* iid) {
    if (!iid) return std::nullopt;
    Iid bytes;
    std::memcpy(bytes.data(), iid, 16);
    return bytes;
}

void log_refused(const char* interface_name, const Iid& requested) {
    static std::mutex lock;
    static std::set<Iid> logged;
    {
        std::lock_guard guard(lock);
        if (!logged.insert(requested).second) return;
    }
    std::string from;
    for (const auto& caller : crash::callers(1, 2)) from += (from.empty() ? "" : " <- ") + caller;
    eprintln("COM: {} refused QueryInterface {{{}}}; called from {}", interface_name, guid_text(requested), from);
}

void fill_traps(const char* interface_name, std::vector<std::uintptr_t>& table) {
    std::vector<std::size_t> empty;
    std::vector<std::string> names;
    for (std::size_t slot = 0; slot < table.size(); ++slot) {
        if (table[slot] != 0) continue;
        empty.push_back(slot);
        names.push_back(std::format("{}::slot {}", interface_name, slot));
    }
    if (empty.empty()) return;
    std::vector<std::uintptr_t> addresses;
    // Stubs are leaked: vtables live for the process.
    new traps::Stubs(traps::build(std::move(names), crash::image_info(), addresses));
    for (std::size_t i = 0; i < empty.size(); ++i) table[empty[i]] = addresses[i];
}

}  // namespace xc::com
