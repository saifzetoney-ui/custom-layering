// Static TLS for manually mapped images. Port of src/tls.rs.
//
// Compiled x64 code finds its TLS block at gs:[0x58][_tls_index]. Only the
// Windows loader can add an index to that per-thread vector and keep it
// filled on every thread, so the host borrows one: it writes a copy of the
// carrier DLL whose template is the image's template, loads it, and stores
// the carrier's index in the image's _tls_index. In the game-run launcher
// the launcher's own index-0 TLS is adopted instead (EXE code reads slot 0).
#pragma once

#include "core/pe.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace xc::tls {

inline constexpr std::uint32_t kDllProcessAttach = 1;

using CarrierSetNotify = void(__stdcall*)(void* notify, void* context);

// The launcher's own TLS at index 0. Layout shared with fixtures/launcher.cpp.
struct SlotZero {
    std::uint32_t index;
    std::size_t reserve;
    std::uint8_t* template_bytes;
    CarrierSetNotify set_notify;
};

// Hands the launcher's index-0 TLS to the next image that needs TLS.
void offer_slot_zero(const SlotZero& slot);

// Every loaded module with a static TLS directory and its index.
std::vector<std::pair<std::string, std::uint32_t>> static_tls_modules();

// An image's TLS directory read from its relocated bytes. Offsets are RVAs.
struct Layout {
    std::size_t template_start = 0, template_end = 0;
    std::uint32_t zero_fill = 0;
    std::size_t index = 0;
    std::vector<std::size_t> callbacks;
    std::uint32_t characteristics = 0;

    static std::optional<Layout> read(const pe::Image& image, std::span<const std::uint8_t> bytes, std::uint64_t base);
    std::size_t template_size() const { return template_end - template_start; }
    // Alignment requested by IMAGE_SCN_ALIGN_* bits, if any.
    std::optional<std::size_t> alignment() const;
};

// Image base and callback RVAs the carrier's notifications run.
struct Callbacks {
    std::uintptr_t base;
    std::vector<std::size_t> rvas;
    void run(std::uint32_t reason) const;
};

// A loaded patched carrier copy (or the adopted launcher slot) owning one index.
class Carrier {
public:
    // Writes and loads a carrier copy whose template is `template_bytes`
    // followed by `zero_fill` zero bytes, or adopts an offered slot zero.
    static Carrier load(std::span<const std::uint8_t> template_bytes, std::uint32_t zero_fill);
    ~Carrier();
    Carrier(Carrier&&) noexcept;
    Carrier& operator=(Carrier&& other) noexcept;
    Carrier(const Carrier&) = delete;

    std::uint32_t index() const { return index_; }

    // Runs the callbacks with DLL_PROCESS_ATTACH on this thread, then
    // forwards later thread attach and detach. `base` must be the sealed
    // image they belong to with imports bound and _tls_index set.
    void attach(std::uintptr_t base, std::vector<std::size_t> rvas);

private:
    Carrier(void* module, std::wstring path, std::uint32_t index, CarrierSetNotify set_notify)
        : module_(module), path_(std::move(path)), index_(index), set_notify_(set_notify) {}
    void release();
    static Carrier adopt(const SlotZero& slot, std::span<const std::uint8_t> template_bytes, std::uint32_t zero_fill);

    void* module_;       // null for the launcher's slot
    std::wstring path_;  // carrier copy, deleted on unload
    std::uint32_t index_;
    CarrierSetNotify set_notify_;
    std::unique_ptr<Callbacks> forwarding_;
};

// Folder holding this module, where the build puts the carrier and probes.
std::wstring module_folder();

}  // namespace xc::tls
