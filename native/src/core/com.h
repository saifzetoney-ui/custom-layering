// Minimal COM objects for host implementations of Xbox interfaces. Port of
// src/com.rs. Each object starts with a vtable pointer and a reference count,
// like any COM object the game calls through. A vtable has a fixed number of
// slots: the methods the host implements and a named trap in every other slot
// (`IDStorageQueueX::slot 7`), so a call to an unmapped method reports which.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xc::com {

inline constexpr std::int32_t kOk = 0;
inline constexpr std::int32_t kNotImpl = static_cast<std::int32_t>(0x80004001);
inline constexpr std::int32_t kNoInterface = static_cast<std::int32_t>(0x80004002);
inline constexpr std::int32_t kPointer = static_cast<std::int32_t>(0x80004003);
inline constexpr std::int32_t kInvalidArg = static_cast<std::int32_t>(0x80070057);

using Iid = std::array<std::uint8_t, 16>;

// HRESULT_FROM_WIN32.
constexpr std::int32_t from_win32(std::uint32_t code) {
    return code == 0 ? kOk : static_cast<std::int32_t>((code & 0xffff) | 0x80070000);
}

// Formats a GUID stored in memory.
std::string guid_text(const Iid& bytes);
std::optional<Iid> read_iid(const void* iid);

// COM vtable, then the host header and state.
template <class T>
struct Object {
    const std::uintptr_t* vtable;
    std::atomic<std::uint32_t> refs;
    // IID the object was created for, if known: QueryInterface then answers
    // only that and IUnknown; without one it answers anything.
    std::optional<Iid> iid;
    const char* interface_name;
    T value;

    template <class... Args>
    static void* create_for(const std::uintptr_t* vtable, const char* interface_name, std::optional<Iid> iid,
                            Args&&... args) {
        return new Object{vtable, 1, iid, interface_name, T{std::forward<Args>(args)...}};
    }
    template <class... Args>
    static void* create(const std::uintptr_t* vtable, Args&&... args) {
        return create_for(vtable, "object", std::nullopt, std::forward<Args>(args)...);
    }
    static Object& get(void* self) { return *static_cast<Object*>(self); }
};

// Logs a refused QueryInterface once per IID.
void log_refused(const char* interface_name, const Iid& requested);

template <class T>
std::uint32_t __stdcall add_ref(void* self) {
    return Object<T>::get(self).refs.fetch_add(1, std::memory_order_acq_rel) + 1;
}

template <class T>
std::uint32_t __stdcall release(void* self) {
    const std::uint32_t left = Object<T>::get(self).refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (left == 0) delete static_cast<Object<T>*>(self);
    return left;
}

// IUnknown::QueryInterface. An object created for a known IID answers that
// IID and IUnknown and refuses (logging once) anything else.
template <class T>
std::int32_t __stdcall query_interface(void* self, const void* iid, void** out) {
    if (!out) return kPointer;
    static constexpr Iid kUnknown = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    const auto& object = Object<T>::get(self);
    const auto requested = read_iid(iid);
    if (object.iid && requested && *requested != *object.iid && *requested != kUnknown) {
        log_refused(object.interface_name, *requested);
        *out = nullptr;
        return kNoInterface;
    }
    add_ref<T>(self);
    *out = self;
    return kOk;
}

// Fills every zero slot of `table` with a named trap; the stubs live for the process.
void fill_traps(const char* interface_name, std::vector<std::uintptr_t>& table);

// A vtable of `slots` entries: IUnknown in 0-2, `methods` at their slot
// numbers, a named trap everywhere else. Lives for the rest of the process.
template <class T>
const std::uintptr_t* vtable(const char* interface_name, std::size_t slots,
                             std::initializer_list<std::pair<std::size_t, std::uintptr_t>> methods) {
    auto* table = new std::vector<std::uintptr_t>(slots, 0);
    (*table)[0] = reinterpret_cast<std::uintptr_t>(&query_interface<T>);
    (*table)[1] = reinterpret_cast<std::uintptr_t>(&add_ref<T>);
    (*table)[2] = reinterpret_cast<std::uintptr_t>(&release<T>);
    for (const auto& [slot, address] : methods) (*table)[slot] = address;
    fill_traps(interface_name, *table);
    return table->data();
}

template <class F>
std::uintptr_t fn(F function) {
    return reinterpret_cast<std::uintptr_t>(function);
}

// The method at `slot` of a COM object, as function pointer type F.
template <class F>
F method(void* object, std::size_t slot) {
    return reinterpret_cast<F>((*static_cast<const std::uintptr_t* const*>(object))[slot]);
}

}  // namespace xc::com
