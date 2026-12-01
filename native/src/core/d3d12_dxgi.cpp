// DXGI bridge for the Xbox device. Port of the DXGI section of src/d3d12x.rs.
// The game asks the device for PC IDXGIDevice IIDs (site 0x142481cd5) to
// reach its adapter and outputs. Xbox DXGI vtables diverge from PC past their
// first slots, so each object is a wrapper over Windows' own DXGI.
#include "core/d3d12_device.h"
#include "core/text.h"

namespace xc::d3d12x {

namespace {

constexpr com::Iid kIidDxgiDevice = {0xfa, 0x77, 0xec, 0x54, 0x77, 0x13, 0xe6, 0x44,
                                     0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c};
constexpr com::Iid kIidDxgiDevice1 = {0x0f, 0x97, 0xdb, 0x77, 0x76, 0x62, 0x48, 0xba,
                                      0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c};

struct DxgiDevice {
    ComPtr<IDXGIAdapter> adapter;
};
struct DxgiAdapter {
    ComPtr<IDXGIAdapter> pc;
};
struct DxgiOutput {
    ComPtr<IDXGIOutput1> pc;
};

// Output slot 21: (format, flags, UINT* count, DXGI_MODE_DESC1* modes), called
// with a null list for the count, then with count x 32-byte entries (site
// 0x142481d97): GetDisplayModeList1. Format 0 (unknown) asks for every mode,
// which PC DXGI does not accept, so the desktop format's modes answer it.
HRESULT __stdcall dxgi_display_modes(void* self, std::int32_t format, UINT flags, UINT* count, DXGI_MODE_DESC1* modes) {
    if (!count) return E_POINTER;
    const DXGI_FORMAT requested = format == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM : static_cast<DXGI_FORMAT>(format);
    return com::Object<DxgiOutput>::get(self).value.pc->GetDisplayModeList1(requested, flags, count, modes);
}

const std::uintptr_t* output_vtable() {
    static const std::uintptr_t* table =
        com::vtable<DxgiOutput>("IDXGIOutputX", 32, {{21, com::fn(&dxgi_display_modes)}});
    return table;
}

// Adapter slot 7, EnumOutputs(index, IDXGIOutput**) (site 0x142481d40).
HRESULT __stdcall dxgi_enum_outputs(void* self, UINT index, void** out) {
    if (!out) return E_POINTER;
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput1> output1;
    HRESULT hr = com::Object<DxgiAdapter>::get(self).value.pc->EnumOutputs(index, &output);
    if (SUCCEEDED(hr)) hr = output.As(&output1);
    if (FAILED(hr)) {
        eprintln("DXGI: no output {} on the adapter: 0x{:08x}", index, static_cast<std::uint32_t>(hr));
        return hr;
    }
    *out = com::Object<DxgiOutput>::create(output_vtable(), std::move(output1));
    return S_OK;
}

const std::uintptr_t* adapter_vtable() {
    static const std::uintptr_t* table =
        com::vtable<DxgiAdapter>("IDXGIAdapterX", 16, {{7, com::fn(&dxgi_enum_outputs)}});
    return table;
}

// IDXGIDevice slot 7, GetAdapter(IDXGIAdapter**): the real PC adapter the
// device runs on, wrapped.
HRESULT __stdcall dxgi_get_adapter(void* self, void** out) {
    if (!out) return E_POINTER;
    *out = com::Object<DxgiAdapter>::create(adapter_vtable(), com::Object<DxgiDevice>::get(self).value.adapter);
    return S_OK;
}

const std::uintptr_t* dxgi_device_vtable() {
    static const std::uintptr_t* table =
        com::vtable<DxgiDevice>("IDXGIDevice (bridge)", 16, {{7, com::fn(&dxgi_get_adapter)}});
    return table;
}

}  // namespace

// Device slot 0: answers the DXGI device IIDs with the bridge, everything
// else as any host object does.
std::int32_t __stdcall device_query_interface(void* self, const void* iid, void** out) {
    const auto requested = com::read_iid(iid);
    if (!out || !requested || (*requested != kIidDxgiDevice && *requested != kIidDxgiDevice1))
        return com::query_interface<Device>(self, iid, out);
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->EnumAdapterByLuid(device(self).pc->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
    if (FAILED(hr)) return hr;
    *out = com::Object<DxgiDevice>::create_for(dxgi_device_vtable(), "IDXGIDevice (bridge)", requested,
                                               std::move(adapter));
    return S_OK;
}

}  // namespace xc::d3d12x
