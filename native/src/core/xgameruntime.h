// Host Gaming Runtime: what the game reaches as xgameruntime.dll. Port of
// src/xgameruntime.rs.
//
// The GDK's XGameRuntimeInitialize loads xgameruntime.dll (site 0x1455e2a52)
// and takes six exports by name. Each GDK API (161 stubs, each calling the
// wrapper at 0x1455de048) calls QueryApiImpl(&guid, &guid, &object), calls
// one method (vtable +0x18 onward) and releases it (+0x10). A
// REGDB_E_CLASSNOTREG result becomes "API not supported" (0x89240107).
//
// process.cpp maps the load to the module holding these functions, the
// layer DLL, which exports them under the runtime's names
// (src/layer/xbox_compat_layer.def). Unimplemented APIs are logged once
// with their GUID and calling stub, and refused.
#pragma once

#include <compare>
#include <cstdint>

namespace xc::xgameruntime {

struct Guid {
    std::uint32_t data1;
    std::uint16_t data2, data3;
    std::uint8_t data4[8];
    auto operator<=>(const Guid&) const = default;
};

}  // namespace xc::xgameruntime

extern "C" {
std::int32_t __stdcall QueryApiImpl(const xc::xgameruntime::Guid* api, const xc::xgameruntime::Guid* iid,
                                    void** object);
std::int32_t __stdcall InitializeApiImplEx2(std::uint64_t version, std::uint64_t config, std::uint64_t flags,
                                            const void* options);
std::int32_t __stdcall InitializeApiImplEx(std::uint64_t version, std::uint64_t config, std::uint64_t flags);
std::int32_t __stdcall InitializeApiImpl(std::uint64_t version, std::uint64_t config);
void __stdcall UninitializeApiImpl();
void __stdcall XErrorReport(std::int32_t result, const char* message);
}
