// Native DXGI presentation for a full-size, single-plane SDR texture. Port
// of src/present.rs.
#pragma once

#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <optional>
#include <string>

namespace xc::present {

struct Presenter {
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swap_chain;
    std::uint32_t width = 0, height = 0;
    std::uint64_t presented = 0;
    bool tearing = false;            // DXGI_PRESENT_ALLOW_TEARING on each present
    HANDLE latency_wait = nullptr;   // frame-latency waitable object, if requested
};

// Copies `source` to the swap chain's back buffer and presents. Creates the
// swap chain on the launcher's largest visible window on first use.
HRESULT frame(std::optional<Presenter>& presenter, ID3D12CommandQueue* queue, ID3D12Resource* source,
              const std::optional<RECT>& rect, std::string& error);

}  // namespace xc::present
