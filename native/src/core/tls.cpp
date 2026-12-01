#include "core/tls.h"

#include "core/text.h"

#include <windows.h>

#include <psapi.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <intrin.h>
#include <mutex>

namespace xc::tls {

namespace {

constexpr const wchar_t* kCarrierName = L"xbox_compat_tls_carrier.dll";
constexpr const wchar_t* kCarrierPrefix = L"xbox_compat_tls_";
constexpr std::uint32_t kScnExecute = 0x2000'0000;
constexpr std::size_t kMaxCallbacks = 4096;

using Callback = void(__stdcall*)(void*, std::uint32_t, void*);
using CarrierIndex = std::uint32_t(__stdcall*)();
using CarrierReserve = std::size_t(__stdcall*)();

std::mutex g_slot_lock;
std::optional<SlotZero> g_slot_zero;
std::atomic<std::uint32_t> g_next_carrier{0};

std::optional<SlotZero> take_slot_zero() {
    std::lock_guard guard(g_slot_lock);
    auto slot = g_slot_zero;
    g_slot_zero.reset();
    return slot;
}

// This thread's TLS block for `index`, found the way compiled code finds it.
std::uint8_t* current_block(std::uint32_t index) {
    auto* vector = reinterpret_cast<std::uint8_t**>(__readgsqword(0x58));
    return vector[index];
}

bool in_code(const pe::Image& image, std::size_t rva) {
    for (const pe::Section& section : image.sections)
        if ((section.characteristics & kScnExecute) && rva >= section.address &&
            rva < std::size_t{section.address} + section.virtual_size)
            return true;
    return false;
}

void __stdcall notify(void* context, std::uint32_t reason) {
    // The Callbacks a Carrier keeps alive until after FreeLibrary returns.
    static_cast<const Callbacks*>(context)->run(reason);
}

// File range of the carrier's TLS template.
std::pair<std::size_t, std::size_t> carrier_template(std::span<const std::uint8_t> dll) {
    pe::BufferSource source(dll);
    const pe::Image image = pe::read(source);
    if (!image.tls || image.tls->second < 40) fail("carrier has no TLS directory");
    const auto at = [&](std::uint32_t address, std::uint32_t size) {
        const auto offset = image.file_offset(address, size);
        if (!offset) fail("carrier TLS data is not file-backed");
        return static_cast<std::size_t>(*offset);
    };
    const std::size_t directory = at(image.tls->first, 40);
    const std::uint64_t start_va = read64(&dll[directory]);
    const std::uint64_t end_va = read64(&dll[directory + 8]);
    if (start_va < image.image_base || end_va < start_va || start_va - image.image_base > UINT32_MAX ||
        end_va - start_va > UINT32_MAX)
        fail("carrier TLS template range is invalid");
    const auto len = static_cast<std::uint32_t>(end_va - start_va);
    const std::size_t offset = at(static_cast<std::uint32_t>(start_va - image.image_base), len);
    return {offset, offset + len};
}

// Deletes carrier copies other processes left behind. A copy a live process
// still has loaded cannot be deleted, so those stay.
void remove_stale_carriers(const std::filesystem::path& directory) {
    std::error_code error;
    const std::wstring own = std::format(L"{}{}_", kCarrierPrefix, GetCurrentProcessId());
    for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
        const std::wstring name = entry.path().filename().wstring();
        if (name.starts_with(kCarrierPrefix) && name.ends_with(L".dll") && !name.starts_with(own))
            std::filesystem::remove(entry.path(), error);
    }
}

template <class T>
T carrier_export(HMODULE module, const char* name) {
    FARPROC procedure = GetProcAddress(module, name);
    if (!procedure) fail("carrier export is missing");
    return reinterpret_cast<T>(procedure);
}

}  // namespace

std::wstring module_folder() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&module_folder), &module);
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        if (len < path.size()) {
            path.resize(len);
            break;
        }
        path.resize(path.size() * 2);
    }
    return std::filesystem::path(path).parent_path().wstring();
}

void offer_slot_zero(const SlotZero& slot) {
    std::lock_guard guard(g_slot_lock);
    g_slot_zero = slot;
}

std::vector<std::pair<std::string, std::uint32_t>> static_tls_modules() {
    std::vector<HMODULE> modules(1024);
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)),
                               &needed))
        return {};
    modules.resize(std::min<std::size_t>(needed / sizeof(HMODULE), modules.size()));
    std::vector<std::pair<std::string, std::uint32_t>> found;
    for (HMODULE module : modules) {
        const auto base = reinterpret_cast<const std::uint8_t*>(module);
        const std::uint8_t* optional = base + read32(base + 0x3c) + 24;
        if (read16(optional) != 0x20b || read32(optional + 108) <= 9) continue;
        const std::uint32_t tls = read32(optional + 112 + 9 * 8);
        if (tls == 0) continue;
        const std::uint64_t index_va = read64(base + tls + 16);
        if (index_va == 0) continue;
        const std::uint32_t index = *reinterpret_cast<const std::uint32_t*>(index_va);
        wchar_t path[MAX_PATH];
        const DWORD len = GetModuleFileNameW(module, path, MAX_PATH);
        found.emplace_back(narrow(std::filesystem::path(std::wstring(path, len)).filename().wstring()), index);
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    return found;
}

std::optional<Layout> Layout::read(const pe::Image& image, std::span<const std::uint8_t> bytes, std::uint64_t base) {
    if (!image.tls) return std::nullopt;
    const auto [address, size] = *image.tls;
    const std::size_t start = address;
    if (size < 40 || start + 40 > bytes.size()) fail("TLS directory is outside the image");
    const std::uint8_t* header = bytes.data() + start;
    const auto field = [&](std::size_t offset) { return read64(header + offset); };
    const auto rva = [&](std::uint64_t va, std::size_t len) -> std::optional<std::size_t> {
        if (va < base) return std::nullopt;
        const std::uint64_t offset = va - base;
        if (offset > bytes.size() || len > bytes.size() - offset) return std::nullopt;
        return static_cast<std::size_t>(offset);
    };

    Layout layout;
    const std::uint64_t data_start = field(0), data_end = field(8);
    if (data_start != 0 || data_end != 0) {
        if (data_end < data_start) fail("TLS template end precedes its start");
        const auto len = static_cast<std::size_t>(data_end - data_start);
        const auto at = rva(data_start, len);
        if (!at) fail("TLS template is outside the image");
        layout.template_start = *at;
        layout.template_end = *at + len;
    }
    const auto index = rva(field(16), 4);
    if (!index) fail("TLS index is outside the image");
    layout.index = *index;

    if (field(24) != 0) {
        auto slot = rva(field(24), 8);
        if (!slot) fail("TLS callback array is outside the image");
        for (std::size_t at = *slot;; at += 8) {
            if (at + 8 > bytes.size()) fail("unterminated TLS callback array");
            const std::uint64_t callback = read64(bytes.data() + at);
            if (callback == 0) break;
            const auto callback_rva = rva(callback, 1);
            if (!callback_rva || !in_code(image, *callback_rva)) fail("TLS callback is outside executable sections");
            if (layout.callbacks.size() == kMaxCallbacks) fail("too many TLS callbacks");
            layout.callbacks.push_back(*callback_rva);
        }
    }
    layout.zero_fill = read32(header + 32);
    layout.characteristics = read32(header + 36);
    return layout;
}

std::optional<std::size_t> Layout::alignment() const {
    const std::uint32_t bits = (characteristics >> 20) & 0xf;
    if (bits == 0) return std::nullopt;
    return std::size_t{1} << (bits - 1);
}

void Callbacks::run(std::uint32_t reason) const {
    for (std::size_t rva : rvas) reinterpret_cast<Callback>(base + rva)(reinterpret_cast<void*>(base), reason, nullptr);
}

Carrier Carrier::load(std::span<const std::uint8_t> template_bytes, std::uint32_t zero_fill) {
    if (auto slot = take_slot_zero()) return adopt(*slot, template_bytes, zero_fill);

    const std::filesystem::path source = std::filesystem::path(module_folder()) / kCarrierName;
    std::ifstream in(source, std::ios::binary);
    if (!in) fail(std::format("cannot read {}", narrow(source.wstring())));
    std::vector<std::uint8_t> dll((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto [reserve_start, reserve_end] = carrier_template(dll);
    const std::size_t reserve = reserve_end - reserve_start;
    const std::uint64_t needed = template_bytes.size() + std::uint64_t{zero_fill};
    if (needed > reserve) fail(std::format("TLS template needs {} bytes; the carrier reserves {}", needed, reserve));
    std::memset(dll.data() + reserve_start, 0, reserve);
    std::memcpy(dll.data() + reserve_start, template_bytes.data(), template_bytes.size());

    std::error_code error;
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / L"xbox-compat-tls";
    std::filesystem::create_directories(directory, error);
    remove_stale_carriers(directory);
    const std::filesystem::path path =
        directory / std::format(L"{}{}_{}.dll", kCarrierPrefix, GetCurrentProcessId(), g_next_carrier.fetch_add(1));
    {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) fail_last_error("writing the TLS carrier copy");
        DWORD written = 0;
        const BOOL ok = WriteFile(file, dll.data(), static_cast<DWORD>(dll.size()), &written, nullptr);
        CloseHandle(file);
        if (!ok || written != dll.size()) {
            std::filesystem::remove(path, error);
            fail("writing the TLS carrier copy failed");
        }
    }
    // The copy imports only kernel32, so the full path is the only file the
    // loader opens from outside System32.
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, 0);
    if (!module) {
        std::filesystem::remove(path, error);
        fail_last_error("loading the TLS carrier copy");
    }
    Carrier carrier(module, path.wstring(), 0, nullptr);
    const auto index = carrier_export<CarrierIndex>(module, "xbox_compat_carrier_index");
    const auto reserved = carrier_export<CarrierReserve>(module, "xbox_compat_carrier_reserve");
    carrier.set_notify_ = carrier_export<CarrierSetNotify>(module, "xbox_compat_carrier_set_notify");
    carrier.index_ = index();
    if (reserved() != reserve) fail("carrier reserve does not match its TLS directory");
    return carrier;
}

// Takes over the launcher's TLS at index 0. Windows copies a new thread's
// block from the launcher's template in memory, so writing the image's
// template there covers every thread started from now on. This thread's
// block is written too. Threads Windows started earlier (loader workers)
// keep the launcher's zero template; the launcher starts none of its own.
Carrier Carrier::adopt(const SlotZero& slot, std::span<const std::uint8_t> template_bytes, std::uint32_t zero_fill) {
    if (slot.index != 0) fail(std::format("the launcher's TLS has index {}, not 0", slot.index));
    const std::uint64_t needed = template_bytes.size() + std::uint64_t{zero_fill};
    if (needed > slot.reserve)
        fail(std::format("TLS template needs {} bytes; the launcher reserves {}", needed, slot.reserve));
    DWORD old = 0;
    if (!VirtualProtect(slot.template_bytes, slot.reserve, PAGE_READWRITE, &old))
        fail_last_error("unprotecting the launcher TLS template");
    std::memset(slot.template_bytes, 0, slot.reserve);
    std::memcpy(slot.template_bytes, template_bytes.data(), template_bytes.size());
    std::memcpy(current_block(0), slot.template_bytes, slot.reserve);
    if (!VirtualProtect(slot.template_bytes, slot.reserve, old, &old))
        fail_last_error("reprotecting the launcher TLS template");
    return Carrier(nullptr, {}, 0, slot.set_notify);
}

Carrier::Carrier(Carrier&& other) noexcept
    : module_(other.module_),
      path_(std::move(other.path_)),
      index_(other.index_),
      set_notify_(other.set_notify_),
      forwarding_(std::move(other.forwarding_)) {
    other.module_ = nullptr;
    other.path_.clear();
}

Carrier& Carrier::operator=(Carrier&& other) noexcept {
    if (this != &other) {
        release();
        module_ = other.module_;
        path_ = std::move(other.path_);
        index_ = other.index_;
        set_notify_ = other.set_notify_;
        forwarding_ = std::move(other.forwarding_);
        other.module_ = nullptr;
        other.path_.clear();
    }
    return *this;
}

Carrier::~Carrier() { release(); }

void Carrier::release() {
    // FreeLibrary delivers process detach to the image's callbacks while
    // `forwarding_` is still alive.
    if (module_) FreeLibrary(static_cast<HMODULE>(module_));
    if (!path_.empty()) DeleteFileW(path_.c_str());
    module_ = nullptr;
    path_.clear();
    forwarding_.reset();
}

void Carrier::attach(std::uintptr_t base, std::vector<std::size_t> rvas) {
    auto callbacks = std::make_unique<Callbacks>(Callbacks{base, std::move(rvas)});
    callbacks->run(kDllProcessAttach);
    set_notify_(reinterpret_cast<void*>(&notify), callbacks.get());
    forwarding_ = std::move(callbacks);
}

}  // namespace xc::tls
