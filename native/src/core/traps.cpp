#include "core/traps.h"

#include "core/text.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <mutex>

namespace xc::traps {

namespace {

constexpr std::size_t kStub = 32;

struct Trap {
    std::string import;
    std::uintptr_t address;
    ImageInfo image;
};

std::mutex g_lock;
std::vector<Trap> g_traps;

[[noreturn]] void __stdcall handler(std::uint32_t index, std::uintptr_t caller) {
    std::string report;
    {
        std::lock_guard guard(g_lock);
        if (index < g_traps.size()) {
            const Trap& trap = g_traps[index];
            std::string site;
            if (caller >= trap.image.base && caller - trap.image.base < trap.image.size) {
                const std::uintptr_t rva = caller - trap.image.base;
                site = std::format("image+0x{:x} (0x{:x} at the preferred base)", rva, trap.image.preferred_base + rva);
            } else {
                site = std::format("0x{:x}", caller);
            }
            report = std::format("{} called from {}", trap.import, site);
        } else {
            report = std::format("trap {}", index);
        }
    }
    eprintln("Unimplemented import: {}", report);
    terminate();
}

}  // namespace

void terminate() {
    TerminateProcess(GetCurrentProcess(), kTrapExitCode);
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

Stubs::~Stubs() { release(); }

Stubs::Stubs(Stubs&& other) noexcept : base_(other.base_), first_(other.first_), last_(other.last_) {
    other.base_ = nullptr;
}

Stubs& Stubs::operator=(Stubs&& other) noexcept {
    if (this != &other) {
        release();
        base_ = other.base_;
        first_ = other.first_;
        last_ = other.last_;
        other.base_ = nullptr;
    }
    return *this;
}

void Stubs::release() {
    if (!base_) return;
    {
        // A later page can reuse these addresses, so forget them first.
        std::lock_guard guard(g_lock);
        for (std::size_t i = first_; i < last_; ++i) g_traps[i].address = 0;
    }
    VirtualFree(base_, 0, MEM_RELEASE);
    base_ = nullptr;
}

Stubs build(std::vector<std::string> imports, const ImageInfo& image, std::vector<std::uintptr_t>& addresses) {
    const std::size_t size = std::max<std::size_t>(imports.size() * kStub, 1);
    void* base = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!base) fail_last_error("allocating trap stubs");
    const auto target = reinterpret_cast<std::uint64_t>(&handler);

    std::size_t first, last;
    addresses.clear();
    addresses.reserve(imports.size());
    {
        std::lock_guard guard(g_lock);
        first = g_traps.size();
        for (std::size_t i = 0; i < imports.size(); ++i) {
            const auto index = static_cast<std::uint32_t>(g_traps.size());
            const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(base) + i * kStub;
            std::uint8_t code[kStub];
            std::memset(code, 0xcc, sizeof code);
            const std::uint8_t prologue[] = {0x48, 0x8b, 0x14, 0x24};  // mov rdx, [rsp]
            std::memcpy(code, prologue, 4);
            code[4] = 0xb9;  // mov ecx, imm32
            std::memcpy(code + 5, &index, 4);
            const std::uint8_t jump[] = {0xff, 0x25, 0, 0, 0, 0};  // jmp [rip]
            std::memcpy(code + 9, jump, 6);
            std::memcpy(code + 15, &target, 8);
            std::memcpy(reinterpret_cast<void*>(address), code, kStub);
            g_traps.push_back(Trap{std::move(imports[i]), address, image});
            addresses.push_back(address);
        }
        last = g_traps.size();
    }
    Stubs stubs(base, first, last);

    DWORD old = 0;
    if (!VirtualProtect(base, size, PAGE_EXECUTE_READ, &old)) fail_last_error("protecting trap stubs");
    FlushInstructionCache(GetCurrentProcess(), base, size);
    return stubs;
}

std::optional<std::string> import_at(std::uintptr_t address) {
    std::lock_guard guard(g_lock);
    for (const Trap& trap : g_traps)
        if (trap.address != 0 && trap.address == address) return trap.import;
    return std::nullopt;
}

}  // namespace xc::traps
