// d3d12_xs.dll entry points and the device object. Port of src/d3d12x.rs.
//
// As with xmem, the GDK reference is NDA-gated, so each signature comes from
// GTA VI's call sites (import-xrefs, then dumpbin /disasm), cited as
// `site 0x...` at the preferred base.
#include "core/d3d12x.h"

#include "core/d3d12_device.h"
#include "core/config.h"
#include "core/text.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <set>

namespace xc::d3d12x {

namespace {

constexpr const char* kLibrary = "d3d12_xs.dll";

std::mutex g_lock;
std::optional<std::array<std::uint8_t, kVirtualMemoryDescSize>> g_virtual_memory;

// HRESULT D3D12SerializeVersionedRootSignature(desc, blob, error_blob): the
// PC layout and contract; error text is logged and handed back.
HRESULT __stdcall serialize_versioned_root_signature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, ID3DBlob** blob,
                                                     ID3DBlob** error_blob) {
    if (!blob) return E_POINTER;
    *blob = nullptr;
    if (error_blob) *error_blob = nullptr;
    if (!desc) return E_INVALIDARG;
    ID3DBlob* out = nullptr;
    ID3DBlob* error = nullptr;
    const HRESULT hr = D3D12SerializeVersionedRootSignature(desc, &out, &error);
    if (error) {
        std::string message(static_cast<const char*>(error->GetBufferPointer()), error->GetBufferSize());
        while (!message.empty() && (message.back() == '\0' || message.back() == '\n' || message.back() == ' '))
            message.pop_back();
        eprintln("D3D12: D3D12SerializeVersionedRootSignature message: {}", message);
        if (error_blob) *error_blob = error;
        else error->Release();
    }
    if (SUCCEEDED(hr)) *blob = out;
    else if (out) out->Release();
    return hr;
}

bool env_set(const wchar_t* name) {
    wchar_t value[2];
    return GetEnvironmentVariableW(name, value, 2) != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
}

// HRESULT D3D12XboxCreateDevice(IDXGIAdapter* adapter, const PARAMS*, REFIID,
// void** device): rcx = null, rdx = parameters, r8 = IID, r9 = the device
// global (site 0x1424785b7); a negative result is fatal. A window already
// exists by then (CreateWindowExW at 0x14247853a).
HRESULT __stdcall create_device(void*, const std::uint8_t* params, const void* iid, void** out) {
    if (!out) return E_POINTER;
    if (config::get_bool("Debug", "D3D12Debug", env_set(L"XBOX_COMPAT_D3D12_DEBUG"))) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
            debug->EnableDebugLayer();
            eprintln("D3D12: debug layer enabled");
        } else {
            eprintln("D3D12: debug layer unavailable");
        }
    }
    ComPtr<ID3D12Device> pc;
    if (const HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&pc)); FAILED(hr)) {
        eprintln("D3D12: device creation failed: 0x{:08x}", static_cast<std::uint32_t>(hr));
        return hr;
    }
    ComPtr<IDXGIFactory4> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(factory->EnumAdapterByLuid(pc->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetDesc(&desc)))
            eprintln("D3D12: adapter = {} (vendor={:#x}, device={:#x})", narrow(desc.Description), desc.VendorId,
                     desc.DeviceId);
    }
    std::array<std::uint8_t, kDeviceParamsSize> copy{};
    if (params) std::memcpy(copy.data(), params, copy.size());
    eprintln("D3D12: device created (PC Direct3D 12, feature level 12_0)");
    *out = com::Object<Device>::create_for(device_vtable(), "ID3D12DeviceX", com::read_iid(iid), std::move(pc), copy,
                                           std::make_shared<VaMappings>());
    return S_OK;
}

// Slot 7, GetNodeCount (site 0x142481d0b).
UINT __stdcall node_count(void* self) { return device(self).pc->GetNodeCount(); }

// Slot 13, CheckFeatureSupport(feature, data, size). Features the PC runtime
// does not know (Xbox-only ones) get its usual E_INVALIDARG.
HRESULT __stdcall check_feature_support(void* self, std::int32_t feature, void* data, UINT size) {
    const HRESULT hr = device(self).pc->CheckFeatureSupport(static_cast<D3D12_FEATURE>(feature), data, size);
    if (FAILED(hr)) {
        static std::mutex lock;
        static std::set<std::int32_t> logged;
        std::lock_guard guard(lock);
        if (logged.insert(feature).second)
            eprintln("D3D12: CheckFeatureSupport({}) not supported by the PC runtime", feature);
    }
    return hr;
}

// Slot 15, GetDescriptorHandleIncrementSize(heap type).
UINT __stdcall descriptor_increment(void* self, std::int32_t kind) {
    return device(self).pc->GetDescriptorHandleIncrementSize(static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(kind));
}

// Slot 37, GetDeviceRemovedReason.
HRESULT __stdcall device_removed_reason(void* self) { return device(self).pc->GetDeviceRemovedReason(); }

}  // namespace

void check_health(ID3D12Device* pc, const char* site) {
    static std::atomic<bool> tripped{false};
    if (tripped.load(std::memory_order_relaxed)) return;
    if (const HRESULT hr = pc->GetDeviceRemovedReason(); FAILED(hr) && !tripped.exchange(true))
        eprintln("D3D12: FIRST device removal observed at {}: 0x{:08x}", site, static_cast<std::uint32_t>(hr));
}

bool is_readable_cpu_range(std::uint64_t address, std::size_t len) {
    if (address == 0 || len == 0) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof info) == 0 || info.State != MEM_COMMIT)
        return false;
    if (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    return address + len <= end && address + len >= address;
}

Slots device_slots() {
    return {
        {0, com::fn(&device_query_interface)}, {7, com::fn(&node_count)},
        {13, com::fn(&check_feature_support)}, {15, com::fn(&descriptor_increment)},
        {37, com::fn(&device_removed_reason)},
    };
}

// Device slots mapped so far. Slots 7-37 match PC ID3D12Device numbering;
// later slots diverge. Every other slot is a named trap.
const std::uintptr_t* device_vtable() {
    static const std::uintptr_t* table = [] {
        auto* entries = new std::vector<std::uintptr_t>(kDeviceSlots, 0);
        (*entries)[0] = com::fn(&com::query_interface<Device>);
        (*entries)[1] = com::fn(&com::add_ref<Device>);
        (*entries)[2] = com::fn(&com::release<Device>);
        for (const Slots& part : {device_slots(), resource_slots(), queue_slots(), list_slots(), view_slots(), pipeline_slots()})
            for (const auto& [slot, address] : part) (*entries)[slot] = address;
        com::fill_traps("ID3D12DeviceX", *entries);
        return entries->data();
    }();
    return table;
}

// HRESULT D3D12ConfigureVirtualMemoryX(const DESC* desc): rcx = a 32-byte
// descriptor; the caller breaks into the debugger on a negative result (site
// 0x141e1cfe0). GTA VI zeroes it and sets only the dword at +4, to
// ceil(physical reservation / 16 GiB) + 2: 3 on Series S, 4 otherwise. The
// reservation follows with XMemVirtualAlloc (site 0x141e1d00a).
//
// On the console this sizes GPU virtual memory before the device exists. A
// PC driver manages GPU virtual memory itself, so the host keeps the
// descriptor for device creation and reports success.
// FILL: field names and the meaning of +4 from D3D12ConfigureVirtualMemoryX
// in the GDK's d3d12_x.h, once a GDK is available.
std::int32_t __stdcall configure_virtual_memory(const std::uint8_t* desc) {
    if (!desc) return E_INVALIDARG;
    std::array<std::uint8_t, kVirtualMemoryDescSize> copy;
    std::memcpy(copy.data(), desc, copy.size());
    std::lock_guard guard(g_lock);
    g_virtual_memory = copy;
    return S_OK;
}

std::optional<std::array<std::uint8_t, kVirtualMemoryDescSize>> virtual_memory_desc() {
    std::lock_guard guard(g_lock);
    return g_virtual_memory;
}

std::vector<HostImport> imports() {
    std::vector<HostImport> hosts = {
        {kLibrary, "D3D12ConfigureVirtualMemoryX", com::fn(&configure_virtual_memory)},
        {kLibrary, "D3D12XboxCreateDevice", com::fn(&create_device)},
        {kLibrary, "D3D12SerializeVersionedRootSignature", com::fn(&serialize_versioned_root_signature)},
    };
    const auto libraries = xbox_library_imports();
    hosts.insert(hosts.end(), libraries.begin(), libraries.end());
    return hosts;
}

}  // namespace xc::d3d12x
