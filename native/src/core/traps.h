// Named traps for imports neither the host nor Windows supplies. Port of
// src/traps.rs: each unresolved import gets a 32-byte stub that passes its
// index and the caller's return address to one handler, which reports
// `library!name` and the calling code, then ends the process.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace xc::traps {

inline constexpr std::uint32_t kTrapExitCode = 0xC0DE0001;

// Image range and preferred base used to print trap callers as RVAs.
struct ImageInfo {
    std::uintptr_t base = 0;
    std::size_t size = 0;
    std::uint64_t preferred_base = 0;
};

// Executable stubs for one image. Destroying it frees them, so it must live
// as long as the image can call them.
class Stubs {
public:
    Stubs() = default;
    Stubs(void* base, std::size_t first, std::size_t last) : base_(base), first_(first), last_(last) {}
    ~Stubs();
    Stubs(Stubs&& other) noexcept;
    Stubs& operator=(Stubs&& other) noexcept;
    Stubs(const Stubs&) = delete;
    Stubs& operator=(const Stubs&) = delete;

private:
    void release();
    void* base_ = nullptr;
    std::size_t first_ = 0, last_ = 0;
};

// One stub per name (`library!name`); addresses come back in the same order.
Stubs build(std::vector<std::string> imports, const ImageInfo& image, std::vector<std::uintptr_t>& addresses);

// The import a stub stands for, if `address` is one.
std::optional<std::string> import_at(std::uintptr_t address);

// Ends the process with kTrapExitCode, skipping DLL detach and atexit,
// which would run more image code through the TLS carrier and shared CRT.
[[noreturn]] void terminate();

}  // namespace xc::traps
