//! Offscreen work for verifying the Windows graphics host independently of a title.

use std::{
    io,
    os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle},
    time::Instant,
};
use windows::{
    core::{IUnknown, Interface},
    Win32::{
        Foundation::{E_FAIL, HANDLE, WAIT_FAILED, WAIT_OBJECT_0, WAIT_TIMEOUT},
        Graphics::{
            Direct3D::D3D_FEATURE_LEVEL_11_0,
            Direct3D12::*,
            Dxgi::Common::{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SAMPLE_DESC},
        },
        System::Threading::{CreateEventW, WaitForSingleObject},
    },
};

const WIDTH: u64 = 1920;
const HEIGHT: u32 = 1080;
const WARMUP: u64 = 16;
const SAMPLES: usize = 120;
const BUDGET_MS: f64 = 1000.0 / 60.0;

pub fn smoke() -> Result<(), Box<dyn std::error::Error>> {
    let mut renderer = Offscreen::new()?;
    let mut samples = Vec::with_capacity(SAMPLES);
    for frame in 1..=WARMUP + SAMPLES as u64 {
        let start = Instant::now();
        let red = if frame % 2 == 0 { 0.25 } else { 0.75 };
        renderer.clear([red, 0.2, 0.4, 1.0])?;
        if frame > WARMUP {
            samples.push(start.elapsed().as_secs_f64() * 1000.0);
        }
    }
    print_stats(samples);
    Ok(())
}

pub struct Offscreen {
    _target: ID3D12Resource,
    _heap: ID3D12DescriptorHeap,
    device: ID3D12Device,
    queue: ID3D12CommandQueue,
    view: D3D12_CPU_DESCRIPTOR_HANDLE,
    allocator: ID3D12CommandAllocator,
    list: ID3D12GraphicsCommandList,
    submission: [Option<ID3D12CommandList>; 1],
    fence: ID3D12Fence,
    event: OwnedHandle,
    completed: u64,
}

impl Offscreen {
    pub fn new() -> Result<Self, Box<dyn std::error::Error>> {
        // SAFETY: The API receives initialized descriptors and output slots.
        unsafe {
            let mut device = None;
            D3D12CreateDevice(None::<&IUnknown>, D3D_FEATURE_LEVEL_11_0, &mut device)?;
            let device: ID3D12Device =
                device.ok_or_else(|| io::Error::other("device creation returned no device"))?;
            let queue: ID3D12CommandQueue =
                device.CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                    Type: D3D12_COMMAND_LIST_TYPE_DIRECT,
                    ..Default::default()
                })?;
            let heap: ID3D12DescriptorHeap =
                device.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                    Type: D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                    NumDescriptors: 1,
                    ..Default::default()
                })?;
            let target = create_target(&device)?;
            let view = heap.GetCPUDescriptorHandleForHeapStart();
            device.CreateRenderTargetView(&target, None, view);

            let allocator: ID3D12CommandAllocator =
                device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT)?;
            let list: ID3D12GraphicsCommandList = device.CreateCommandList(
                0,
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                &allocator,
                None::<&ID3D12PipelineState>,
            )?;
            list.Close()?;
            let submission = [Some(list.cast::<ID3D12CommandList>()?)];
            let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE)?;
            let raw_event = CreateEventW(None, false, false, None)?;
            let event = OwnedHandle::from_raw_handle(raw_event.0);
            Ok(Self {
                _target: target,
                _heap: heap,
                device,
                queue,
                view,
                allocator,
                list,
                submission,
                fence,
                event,
                completed: 0,
            })
        }
    }

    pub fn clear(&mut self, color: [f32; 4]) -> Result<(), Box<dyn std::error::Error>> {
        // D3D12 reserves u64::MAX as the device-removed value.
        let frame = self
            .completed
            .checked_add(1)
            .filter(|&n| n != u64::MAX)
            .ok_or_else(|| io::Error::other("GPU fence counter exhausted"))?;
        let handle = HANDLE(self.event.as_raw_handle());
        // SAFETY: Prior calls waited for the fence before returning. The heap,
        // target, and submission objects remain live through completion.
        unsafe {
            self.allocator.Reset()?;
            self.list
                .Reset(&self.allocator, None::<&ID3D12PipelineState>)?;
            self.list.ClearRenderTargetView(self.view, &color, None);
            self.list.Close()?;
            self.queue.ExecuteCommandLists(&self.submission);
            // These failures leave submitted work possibly in flight. Exit the
            // smoke-test process instead of dropping resources used by that work.
            if let Err(err) = self.queue.Signal(&self.fence, frame) {
                stop(&format!("queue signal: {err}"));
            }
            if let Err(err) = self.fence.SetEventOnCompletion(frame, handle) {
                stop(&format!("fence event: {err}"));
            }
            match WaitForSingleObject(handle, 5_000) {
                WAIT_OBJECT_0 => {}
                WAIT_TIMEOUT => stop("GPU fence timed out after 5 seconds"),
                WAIT_FAILED => stop(&format!("fence wait: {}", io::Error::last_os_error())),
                result => stop(&format!("unexpected fence wait result: {}", result.0)),
            }
            let completed = self.fence.GetCompletedValue();
            if completed == u64::MAX {
                stop(&format!(
                    "device removed: {:?}",
                    self.device.GetDeviceRemovedReason()
                ));
            }
            if completed < frame {
                stop("fence event fired before the submitted work completed");
            }
        }
        self.completed = frame;
        Ok(())
    }
}

unsafe fn create_target(device: &ID3D12Device) -> windows::core::Result<ID3D12Resource> {
    let mut target = None;
    // SAFETY: The output slot and both descriptors live across the call. The
    // resource is a single-sample 2D render target on the device's default heap.
    unsafe {
        device.CreateCommittedResource(
            &D3D12_HEAP_PROPERTIES {
                Type: D3D12_HEAP_TYPE_DEFAULT,
                CreationNodeMask: 1,
                VisibleNodeMask: 1,
                ..Default::default()
            },
            D3D12_HEAP_FLAG_NONE,
            &D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                Width: WIDTH,
                Height: HEIGHT,
                DepthOrArraySize: 1,
                MipLevels: 1,
                Format: DXGI_FORMAT_R8G8B8A8_UNORM,
                SampleDesc: DXGI_SAMPLE_DESC {
                    Count: 1,
                    Quality: 0,
                },
                Flags: D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                ..Default::default()
            },
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            None,
            &mut target,
        )?;
    }
    target.ok_or_else(|| windows::core::Error::new(E_FAIL, "resource creation returned no texture"))
}

fn print_stats(mut samples: Vec<f64>) {
    samples.sort_by(f64::total_cmp);
    let count = samples.len();
    let mean = samples.iter().sum::<f64>() / count as f64;
    let p95 = samples[(count * 95).div_ceil(100) - 1];
    let worst = samples[count - 1];
    let over_budget = samples.iter().filter(|&&ms| ms > BUDGET_MS).count();
    println!("D3D12 offscreen clear ({WIDTH}x{HEIGHT}, {count} measured submissions)");
    println!(
        "Record through GPU completion: mean {mean:.3} ms, p95 {p95:.3} ms, worst {worst:.3} ms"
    );
    println!("Over the {BUDGET_MS:.2} ms budget: {over_budget}/{count}");
    println!("This measures a synthetic clear. GTA VI performance is unmeasured.");
}

fn stop(reason: &str) -> ! {
    eprintln!("Direct3D 12 smoke test failed: {reason}");
    std::process::exit(1);
}
