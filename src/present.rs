//! Native DXGI presentation for a full-size, single-plane SDR texture.

use std::mem::ManuallyDrop;
use windows::{
    core::{Error, Interface, Result, BOOL, HRESULT},
    Win32::{
        Foundation::{HWND, LPARAM, RECT},
        Graphics::{
            Direct3D12::*,
            Dxgi::{Common::*, *},
        },
        System::Threading::GetCurrentProcessId,
        UI::WindowsAndMessaging::{EnumWindows, GetClientRect, GetWindowThreadProcessId, IsWindowVisible},
    },
};

pub struct Presenter {
    swap_chain: IDXGISwapChain3,
    width: u32,
    height: u32,
    presented: u64,
}

fn unsupported(reason: &str) -> Error {
    Error::new(HRESULT(crate::com::E_NOTIMPL), reason)
}

fn output_window() -> Result<HWND> {
    struct Selection {
        pid: u32,
        window: HWND,
        area: u64,
    }

    unsafe extern "system" fn select(window: HWND, context: LPARAM) -> BOOL {
        // SAFETY: EnumWindows runs synchronously with a live local Selection.
        let selection = unsafe { &mut *(context.0 as *mut Selection) };
        let mut pid = 0;
        // SAFETY: The enumerated window and output slot are valid for these calls.
        unsafe {
            GetWindowThreadProcessId(window, Some(&mut pid));
            if pid == selection.pid && IsWindowVisible(window).as_bool() {
                let mut rect = RECT::default();
                if GetClientRect(window, &mut rect).is_ok() {
                    let area = u64::from(rect.right.max(0) as u32) * u64::from(rect.bottom.max(0) as u32);
                    if area > selection.area {
                        selection.area = area;
                        selection.window = window;
                    }
                }
            }
        }
        BOOL(1)
    }

    let mut selection = Selection {
        // SAFETY: The current process ID requires no input.
        pid: unsafe { GetCurrentProcessId() },
        window: HWND::default(),
        area: 0,
    };
    // SAFETY: The callback sees an exclusive pointer to the local Selection.
    unsafe { EnumWindows(Some(select), LPARAM(std::ptr::from_mut(&mut selection) as isize)) }?;
    if selection.window.is_invalid() {
        return Err(unsupported("no visible render window owned by the launcher"));
    }
    Ok(selection.window)
}

impl Presenter {
    fn new(queue: &ID3D12CommandQueue, width: u32, height: u32) -> Result<Self> {
        let window = output_window()?;
        // SAFETY: A live direct queue is associated with a window in this process.
        let swap_chain = unsafe {
            let factory: IDXGIFactory2 = CreateDXGIFactory1()?;
            let swap_chain = factory.CreateSwapChainForHwnd(
                queue,
                window,
                &DXGI_SWAP_CHAIN_DESC1 {
                    Width: width,
                    Height: height,
                    Format: DXGI_FORMAT_R8G8B8A8_UNORM,
                    SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                    BufferUsage: DXGI_USAGE_RENDER_TARGET_OUTPUT,
                    BufferCount: 2,
                    Scaling: DXGI_SCALING_STRETCH,
                    SwapEffect: DXGI_SWAP_EFFECT_FLIP_DISCARD,
                    AlphaMode: DXGI_ALPHA_MODE_IGNORE,
                    ..Default::default()
                },
                None,
                None::<&IDXGIOutput>,
            )?;
            factory.MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER)?;
            swap_chain.cast::<IDXGISwapChain3>()?
        };
        Ok(Self { swap_chain, width, height, presented: 0 })
    }

    pub fn frame(
        presenter: &mut Option<Self>,
        queue: &ID3D12CommandQueue,
        source: &ID3D12Resource,
        rect: Option<RECT>,
    ) -> Result<()> {
        // SAFETY: Queue and texture are live native objects.
        unsafe {
            let desc = source.GetDesc();
            let width = u32::try_from(desc.Width).map_err(|_| unsupported("present width exceeds DXGI"))?;
            if desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
                || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM
                || desc.SampleDesc.Count != 1
                || desc.MipLevels != 1
                || desc.DepthOrArraySize != 1
                || rect.is_some_and(|rect| rect.left != 0 || rect.top != 0
                    || u32::try_from(rect.right).ok() != Some(width)
                    || u32::try_from(rect.bottom).ok() != Some(desc.Height))
                || queue.GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT
            {
                return Err(unsupported("unsupported present texture or source rectangle"));
            }
            if presenter.is_none() {
                *presenter = Some(Self::new(queue, width, desc.Height)?);
            }
            let this = presenter.as_mut().unwrap();
            if (this.width, this.height) != (width, desc.Height) {
                return Err(unsupported("present texture dimensions changed"));
            }

            let mut device: Option<ID3D12Device> = None;
            queue.GetDevice(&mut device)?;
            let device = device.ok_or_else(|| unsupported("present queue has no device"))?;
            let direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
            let allocator: ID3D12CommandAllocator = device.CreateCommandAllocator(direct)?;
            let list: ID3D12GraphicsCommandList =
                device.CreateCommandList(0, direct, &allocator, None::<&ID3D12PipelineState>)?;
            let dest: ID3D12Resource = this.swap_chain.GetBuffer(this.swap_chain.GetCurrentBackBufferIndex())?;
            // Textures entering PresentX are expected in COMMON/PRESENT.
            list.ResourceBarrier(&[
                transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition(&dest, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
            ]);
            list.CopyResource(&dest, source);
            list.ResourceBarrier(&[
                transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                transition(&dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
            ]);
            list.Close()?;
            queue.ExecuteCommandLists(&[Some(list.clone().into())]);
            // Wait before releasing the temporary allocator and texture. This
            // is a correctness-first path and can stall the frame.
            if let Err(error) = crate::d3d12x::wait_for_queue(queue) {
                eprintln!("D3D12: present copy did not complete: {error}");
                std::process::exit(1);
            }
            device.GetDeviceRemovedReason()?;
            let outcome = this.swap_chain.Present(0, DXGI_PRESENT(0));
            outcome.ok()?;
            if outcome == HRESULT(0) {
                this.presented += 1;
                if this.presented == 1 {
                    eprintln!("D3D12: presented a {width}x{} SDR frame through DXGI", desc.Height);
                }
            }
        }
        Ok(())
    }
}

fn transition(
    resource: &ID3D12Resource,
    before: D3D12_RESOURCE_STATES,
    after: D3D12_RESOURCE_STATES,
) -> D3D12_RESOURCE_BARRIER {
    // SAFETY: The barrier borrows the live COM object without releasing it.
    let borrowed = unsafe { ID3D12Resource::from_raw(resource.as_raw()) };
    D3D12_RESOURCE_BARRIER {
        Type: D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        Flags: D3D12_RESOURCE_BARRIER_FLAG_NONE,
        Anonymous: D3D12_RESOURCE_BARRIER_0 {
            Transition: ManuallyDrop::new(D3D12_RESOURCE_TRANSITION_BARRIER {
                pResource: ManuallyDrop::new(Some(borrowed)),
                Subresource: D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                StateBefore: before,
                StateAfter: after,
            }),
        },
    }
}
