#include "core/present.h"

#include "core/d3d12_device.h"
#include "core/config.h"
#include "core/text.h"
#include "core/traps.h"

namespace xc::present {

namespace {

using Microsoft::WRL::ComPtr;

HRESULT unsupported(std::string& error, const char* reason) {
    error = reason;
    return E_NOTIMPL;
}

// The launcher's largest visible window: the title created it before the device.
HWND output_window() {
    struct Selection {
        DWORD pid;
        HWND window;
        std::uint64_t area;
    } selection{GetCurrentProcessId(), nullptr, 0};
    EnumWindows(
        [](HWND window, LPARAM context) -> BOOL {
            auto& s = *reinterpret_cast<Selection*>(context);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            RECT rect{};
            if (pid == s.pid && IsWindowVisible(window) && GetClientRect(window, &rect)) {
                const std::uint64_t area =
                    std::uint64_t(std::max<LONG>(rect.right, 0)) * std::uint64_t(std::max<LONG>(rect.bottom, 0));
                if (area > s.area) {
                    s.area = area;
                    s.window = window;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&selection));
    return selection.window;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

// Optional readback of the exact source sent to DXGI. Sample a grid after
// the present fence completes so a startup clear can be distinguished from
// frame content without saving title pixels or adding a second GPU wait.
struct FrameProbe {
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 size = 0;

    void record(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* source,
                const D3D12_RESOURCE_DESC& desc) {
        device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &size);
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        const D3D12_RESOURCE_DESC target{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
            {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        if (const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)); FAILED(hr)) {
            eprintln("D3D12: frame readback allocation failed ({:#010x})", static_cast<std::uint32_t>(hr));
            return;
        }
        const D3D12_TEXTURE_COPY_LOCATION dst{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {layout}};
        D3D12_TEXTURE_COPY_LOCATION src{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        src.SubresourceIndex = 0;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }

    void log(std::uint64_t frame, UINT width, UINT height) const {
        if (!buffer) return;
        void* mapped = nullptr;
        const D3D12_RANGE read{0, static_cast<SIZE_T>(size)};
        if (const HRESULT hr = buffer->Map(0, &read, &mapped); FAILED(hr)) {
            eprintln("D3D12: frame readback map failed ({:#010x})", static_cast<std::uint32_t>(hr));
            return;
        }
        unsigned nonblack = 0, different = 0;
        std::uint32_t first = 0;
        const auto* pixels = static_cast<const std::uint8_t*>(mapped) + layout.Offset;
        constexpr unsigned grid = 32;
        for (unsigned y = 0; y < grid; ++y) {
            const auto* row = pixels + (std::uint64_t{height} * y / grid) * layout.Footprint.RowPitch;
            for (unsigned x = 0; x < grid; ++x) {
                std::uint32_t rgb = 0;
                std::memcpy(&rgb, row + 4 * (std::uint64_t{width} * x / grid), sizeof rgb);
                rgb &= 0xffffff;
                if (x == 0 && y == 0) first = rgb;
                nonblack += rgb != 0;
                different += rgb != first;
            }
        }
        const D3D12_RANGE written{0, 0};
        buffer->Unmap(0, &written);
        eprintln("D3D12: present {} readback: {}/{} nonblack pixels, {} differ from the first", frame, nonblack, grid * grid, different);
    }
};

HRESULT create(ID3D12CommandQueue* queue, std::uint32_t width, std::uint32_t height, Presenter& out,
               std::string& error) {
    const HWND window = output_window();
    if (!window) return unsupported(error, "no visible render window owned by the launcher");
    ComPtr<IDXGIFactory2> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return error = "CreateDXGIFactory1", hr;
    // Tearing needs DXGI 1.5 support and a flip-model swap chain; the waitable
    // object caps queued frames so presents do not add latency.
    BOOL tearing_supported = FALSE;
    if (ComPtr<IDXGIFactory5> factory5; SUCCEEDED(factory.As(&factory5)))
        factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing_supported, sizeof tearing_supported);
    out.tearing = tearing_supported && config::get_bool("Present", "AllowTearing", true);
    const bool waitable = config::get_bool("Present", "WaitableSwapChain", true);
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = {1, 0};
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = (out.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) |
                 (waitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0);
    ComPtr<IDXGISwapChain1> swap_chain;
    hr = factory->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, &swap_chain);
    if (FAILED(hr)) return error = "CreateSwapChainForHwnd", hr;
    hr = factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(hr)) return error = "MakeWindowAssociation", hr;
    hr = swap_chain.As(&out.swap_chain);
    if (FAILED(hr)) return error = "IDXGISwapChain3", hr;
    if (waitable) {
        out.swap_chain->SetMaximumFrameLatency(1);
        out.latency_wait = out.swap_chain->GetFrameLatencyWaitableObject();
    }
    eprintln("D3D12: swap chain {}x{} (flip discard{}{})", width, height, out.tearing ? ", tearing" : "",
             waitable ? ", waitable latency 1" : "");
    out.width = width;
    out.height = height;
    return S_OK;
}

}  // namespace

HRESULT frame(std::optional<Presenter>& presenter, ID3D12CommandQueue* queue, ID3D12Resource* source,
              const std::optional<RECT>& rect, std::string& error) {
    const D3D12_RESOURCE_DESC desc = source->GetDesc();
    if (desc.Width > UINT32_MAX) return unsupported(error, "present width exceeds DXGI");
    const auto width = static_cast<std::uint32_t>(desc.Width);
    const bool full_rect = !rect || (rect->left == 0 && rect->top == 0 && rect->right == static_cast<LONG>(width) &&
                                     rect->bottom == static_cast<LONG>(desc.Height));
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 || !full_rect ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return unsupported(error, "unsupported present texture or source rectangle");
    if (!presenter) {
        Presenter created;
        if (const HRESULT hr = create(queue, width, desc.Height, created, error); FAILED(hr)) return hr;
        presenter = std::move(created);
    }
    if (presenter->width != width || presenter->height != desc.Height)
        return unsupported(error, "present texture dimensions changed");

    // Wait for the swap chain to accept another frame before using its buffer.
    if (presenter->latency_wait) WaitForSingleObjectEx(presenter->latency_wait, 1000, TRUE);
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> dest;
    HRESULT hr = queue->GetDevice(IID_PPV_ARGS(&device));
    if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    if (SUCCEEDED(hr))
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    if (SUCCEEDED(hr))
        hr = presenter->swap_chain->GetBuffer(presenter->swap_chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&dest));
    if (FAILED(hr)) return error = "preparing the present copy", hr;
    // Textures entering PresentX are expected in COMMON/PRESENT.
    const D3D12_RESOURCE_BARRIER before[] = {
        transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(dest.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
    const D3D12_RESOURCE_BARRIER after[] = {
        transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
        transition(dest.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)};
    list->ResourceBarrier(2, before);
    list->CopyResource(dest.Get(), source);
    FrameProbe probe;
    const auto sample = presenter->presented + 1;
    if (sample == 1 && config::get_bool("Debug", "TraceGraphicsTables", false))
        eprintln("D3D12: present source {:#x} format {}", reinterpret_cast<std::uintptr_t>(source), static_cast<unsigned>(desc.Format));
    static const bool readback = config::get_bool("Debug", "TracePresentPixels", false);
    if (readback && (sample == 1 || sample == 30 || sample == 120 || sample == 300 || sample % 600 == 0))
        probe.record(device.Get(), list.Get(), source, desc);
    list->ResourceBarrier(2, after);
    if (FAILED(hr = list->Close())) return error = "closing the present copy", hr;
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    // Wait before releasing the temporary allocator; correctness first, and
    // it can stall the frame.
    std::string wait_error;
    if (!d3d12x::wait_for_queue(queue, wait_error)) {
        eprintln("D3D12: present copy did not complete: {}", wait_error);
        traps::terminate();
    }
    if (FAILED(hr = device->GetDeviceRemovedReason())) return error = "device removed", hr;
    hr = presenter->swap_chain->Present(0, presenter->tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (FAILED(hr)) return error = "Present", hr;
    if (hr == S_OK) {
        if (++presenter->presented == 1)
            eprintln("D3D12: presented a {}x{} SDR frame through DXGI", width, desc.Height);
        probe.log(sample, width, desc.Height);
    }
    return hr;
}

}  // namespace xc::present
