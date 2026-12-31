/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The window server of Windows, driven through DirectComposition: each remote layer is a child window that a tree of
//! visuals targets, which the presentation takes as a child of its own window.

mod child_windows;
mod device;
mod remote_layer;
mod surface;
mod swap_chain;
mod video;

use super::{RemoteLayer, WindowServer};
use crate::raster_host::{FrameHandOff, RasterHost};
use libcompositing_rust::display_list::layers::WindowServerCompositing;
use libcore_rust::process::terminate_immediately;
use libgfx_rust::{Color, IntSize};
use libmedia_rust::video_surface::VideoSurface;
use std::cell::{Cell, RefCell};
use std::collections::{HashMap, VecDeque};
use std::ffi::c_void;
use std::rc::{Rc, Weak};
use windows::Win32::Foundation::PRESENTATION_ERROR_LOST;
use windows::Win32::Graphics::Direct3D11::{
    D3D11_BIND_RENDER_TARGET, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_SHARED,
    D3D11_RESOURCE_MISC_SHARED_NTHANDLE, D3D11_SUBRESOURCE_DATA, D3D11_TEXTURE2D_DESC, D3D11_USAGE_DEFAULT,
    ID3D11Texture2D,
};
use windows::Win32::Graphics::Direct3D12::{ID3D12CommandQueue, ID3D12Device};
use windows::Win32::Graphics::DirectComposition::{
    DCompositionCreateDevice2, DCompositionCreateDevice3, IDCompositionDesktopDevice, IDCompositionDevice4,
    IDCompositionTexture, IDCompositionVisual2,
};
use windows::Win32::Graphics::Dxgi::Common::{
    DXGI_ALPHA_MODE_PREMULTIPLIED, DXGI_COLOR_SPACE_TYPE, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SAMPLE_DESC,
};
use windows::Win32::Graphics::Dxgi::{
    DXGI_ERROR_DEVICE_HUNG, DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET, IDXGIAdapter1, IDXGIFactory2,
};
use windows::core::{HRESULT, IUnknown, Interface};

pub use surface::SharedTexture;

/// The GPU that the main thread's Skia context paints with on Direct3D 12.
pub(super) struct GpuDevice {
    pub adapter: IDXGIAdapter1,
    pub queue: ID3D12CommandQueue,
    /// The Skia backend context, which tells the surfaces it paints apart from others.
    pub backend_context: *const c_void,
}

impl GpuDevice {
    /// None while the Direct3D 12 device works.
    fn reason_device_was_removed(&self) -> Option<windows::core::Error> {
        let mut device: Option<ID3D12Device> = None;
        // SAFETY: The queue is live, and the device is written on success.
        unsafe { self.queue.GetDevice(&raw mut device) }.ok()?;
        // SAFETY: The device is live.
        unsafe { device?.GetDeviceRemovedReason() }.err()
    }
}

/// Whether the error says that a device, or what DirectComposition presents composition textures with, is gone for good.
fn is_loss_of_gpu(code: HRESULT) -> bool {
    [
        PRESENTATION_ERROR_LOST,
        DXGI_ERROR_DEVICE_HUNG,
        DXGI_ERROR_DEVICE_REMOVED,
        DXGI_ERROR_DEVICE_RESET,
    ]
    .contains(&code)
}

const MAXIMUM_COUNT_OF_COMPOSITION_TEXTURES_FILLED_WITH_COLORS: usize = 256;
const MAXIMUM_COUNT_OF_PREPARED_VIDEO_TEXTURES: usize = 4;

thread_local! {
    /// The window servers that were told to let go of composition textures, some of them since their latest commit.
    static WINDOW_SERVERS_TO_LET_GO: RefCell<Vec<Rc<Shared>>> = const { RefCell::new(Vec::new()) };
}

/// Gives back the memory of the surfaces that were let go of. The window server holds on to it too until a commit tells
/// it that the surfaces are gone, which no frame may come to do.
pub fn give_back_memory_of_released_surfaces() {
    if !device::d3d11_device_has_released_textures() {
        return;
    }
    for window_server in WINDOW_SERVERS_TO_LET_GO.take() {
        if window_server.is_to_let_go_since_commit.get() {
            window_server.commit();
        }
    }
    device::destroy_released_textures_of_d3d11_device();
}

struct PreparedVideoTexture {
    frame_id: u64,
    shown_size: IntSize,
    color_space: DXGI_COLOR_SPACE_TYPE,
    texture: video::VideoCompositionTexture,
}

/// What a window server and its remote layers share.
pub(super) struct Shared {
    pub raster: RasterHost,
    pub gpu: GpuDevice,
    pub device: IDCompositionDesktopDevice,
    /// None where the window server cannot show surfaces as they are, which it then shows by copying them into swap
    /// chains.
    pub device_showing_composition_textures: Option<IDCompositionDevice4>,
    pub dxgi_factory: IDXGIFactory2,
    is_to_let_go_since_commit: Cell<bool>,
    /// Each with the visual that holds it, as colors come and go as surfaces do.
    composition_textures_filled_with_colors: RefCell<HashMap<Color, (IDCompositionTexture, IDCompositionVisual2)>>,
    nv12_video_composition_supported: Cell<Option<bool>>,
    p010_video_composition_supported: Cell<Option<bool>>,
    prepared_video_textures: RefCell<VecDeque<PreparedVideoTexture>>,
    layers: RefCell<Vec<Weak<RefCell<remote_layer::LayerState>>>>,
    holds_changes_off_screen: Cell<bool>,
}

impl Shared {
    pub(super) fn holds_changes_off_screen(&self) -> bool {
        self.holds_changes_off_screen.get()
    }

    pub(super) fn commit(&self) {
        if self.holds_changes_off_screen.get() {
            return;
        }
        self.is_to_let_go_since_commit.set(false);
        // SAFETY: The device is live.
        if let Err(error) = unsafe { self.device.Commit() } {
            self.exit_if_gpu_was_lost(&error);
            ak::warnln!("Compositor: Unable to commit the visuals of remote layers: {error}");
        }
    }

    /// Tells that the next commit has the window server let go of a composition texture.
    fn is_to_let_go_of_composition_texture(self: &Rc<Self>) {
        if !self.is_to_let_go_since_commit.replace(true) {
            WINDOW_SERVERS_TO_LET_GO.with_borrow_mut(|window_servers| {
                if !window_servers.iter().any(|window_server| Rc::ptr_eq(window_server, self)) {
                    window_servers.push(self.clone());
                }
            });
        }
    }

    /// No visual, swap chain or presentation manager survives the loss of the GPU, or of what the window server composes
    /// with, so the Compositor exits and the Browser relaunches it, as when Skia finds its context lost.
    pub(super) fn exit_if_gpu_was_lost(&self, error: &windows::core::Error) {
        let removal_of_d3d12_device = self.gpu.reason_device_was_removed();
        let removal_of_d3d11_device = device::reason_d3d11_device_was_removed();
        if !is_loss_of_gpu(error.code()) && removal_of_d3d12_device.is_none() && removal_of_d3d11_device.is_none() {
            return;
        }
        let describe = |removal: Option<windows::core::Error>| {
            removal.map_or_else(|| "not removed".to_string(), |reason| format!("removed: {reason}"))
        };
        ak::warnln!(
            "Compositor: The GPU was lost, so the Compositor exits to be relaunched: {error} (Direct3D 12 device {}, \
             Direct3D 11 device {})",
            describe(removal_of_d3d12_device),
            describe(removal_of_d3d11_device),
        );
        terminate_immediately(1);
    }

    /// A texture of one pixel of the color, which a visual scales up into a fill.
    pub(super) fn composition_texture_filled_with(&self, color: Color) -> Option<IDCompositionTexture> {
        let device = self.device_showing_composition_textures.as_ref()?;
        if let Some((texture, _)) = self.composition_textures_filled_with_colors.borrow().get(&color) {
            return Some(texture.clone());
        }
        let created = create_composition_texture_filled_with(device, color)
            .and_then(|texture| Ok((surface::create_visual_holding(device, &texture)?, texture)));
        let (holder, texture) = match created {
            Ok(created) => created,
            Err(error) => {
                ak::warnln!("Compositor: Unable to create a composition texture of a color: {error}");
                return None;
            }
        };
        let mut textures = self.composition_textures_filled_with_colors.borrow_mut();
        if textures.len() >= MAXIMUM_COUNT_OF_COMPOSITION_TEXTURES_FILLED_WITH_COLORS {
            textures.clear();
        }
        textures.insert(color, (texture.clone(), holder));
        Some(texture)
    }

    fn video_composition_support_cell(&self, bit_depth: u8) -> &Cell<Option<bool>> {
        if bit_depth > 8 {
            &self.p010_video_composition_supported
        } else {
            &self.nv12_video_composition_supported
        }
    }

    fn create_video_composition_texture(
        &self,
        surface: &VideoSurface,
        shown_size: IntSize,
        color_space: DXGI_COLOR_SPACE_TYPE,
    ) -> Option<video::VideoCompositionTexture> {
        let device4 = self.device_showing_composition_textures.as_ref()?;
        let d3d11_device1 = device::d3d11_device_for_composition_textures()?;
        let support_cell = self.video_composition_support_cell(surface.bit_depth());
        if support_cell.get() == Some(false) {
            return None;
        }
        match video::VideoCompositionTexture::create(device4, &d3d11_device1, surface, shown_size, color_space) {
            Ok(texture) => {
                support_cell.set(Some(true));
                Some(texture)
            }
            Err(video::CreateVideoCompositionTextureError::Windows {
                error,
                failed_in_set_source_rect,
            }) => {
                self.exit_if_gpu_was_lost(&error);
                let odd_dimensions = shown_size.width % 2 != 0 || shown_size.height % 2 != 0;
                if support_cell.get().is_none() && !(failed_in_set_source_rect && odd_dimensions) {
                    ak::warnln!(
                        "Compositor: DirectComposition cannot show {} video composition textures, falling back to Skia: {error}",
                        if surface.bit_depth() > 8 { "P010" } else { "NV12" },
                    );
                    support_cell.set(Some(false));
                }
                None
            }
            Err(video::CreateVideoCompositionTextureError::InvalidSurface(reason)) => {
                ak::warnln!("Compositor: Skipping DirectComposition video texture: {reason}");
                None
            }
        }
    }

    fn prepare_video_composition_texture(
        &self,
        frame_id: u64,
        surface: &VideoSurface,
        shown_size: IntSize,
        color_space: DXGI_COLOR_SPACE_TYPE,
    ) -> bool {
        if self.prepared_video_textures.borrow().iter().any(|entry| {
            entry.frame_id == frame_id && entry.shown_size == shown_size && entry.color_space == color_space
        }) {
            return true;
        }
        let Some(texture) = self.create_video_composition_texture(surface, shown_size, color_space) else {
            return false;
        };
        let mut cache = self.prepared_video_textures.borrow_mut();
        while cache.len() >= MAXIMUM_COUNT_OF_PREPARED_VIDEO_TEXTURES {
            cache.pop_front();
        }
        cache.push_back(PreparedVideoTexture {
            frame_id,
            shown_size,
            color_space,
            texture,
        });
        true
    }

    fn take_or_create_video_composition_texture(
        &self,
        frame_id: u64,
        surface: &VideoSurface,
        shown_size: IntSize,
        color_space: DXGI_COLOR_SPACE_TYPE,
    ) -> Option<video::VideoCompositionTexture> {
        let cached = {
            let mut cache = self.prepared_video_textures.borrow_mut();
            cache
                .iter()
                .position(|entry| {
                    entry.frame_id == frame_id && entry.shown_size == shown_size && entry.color_space == color_space
                })
                .and_then(|index| cache.remove(index))
                .map(|entry| entry.texture)
        };
        cached.or_else(|| self.create_video_composition_texture(surface, shown_size, color_space))
    }
}

fn create_composition_texture_filled_with(
    device: &IDCompositionDevice4,
    color: Color,
) -> windows::core::Result<IDCompositionTexture> {
    let d3d11_device = device::d3d11_device_for_composition_textures()
        .ok_or_else(|| windows::core::Error::from(windows::Win32::Foundation::E_FAIL))?;
    let description = D3D11_TEXTURE2D_DESC {
        Width: 1,
        Height: 1,
        MipLevels: 1,
        ArraySize: 1,
        Format: DXGI_FORMAT_R8G8B8A8_UNORM,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Usage: D3D11_USAGE_DEFAULT,
        BindFlags: (D3D11_BIND_RENDER_TARGET.0 | D3D11_BIND_SHADER_RESOURCE.0) as u32,
        CPUAccessFlags: 0,
        // A texture that cannot be shared is not taken as a composition texture.
        MiscFlags: (D3D11_RESOURCE_MISC_SHARED.0 | D3D11_RESOURCE_MISC_SHARED_NTHANDLE.0) as u32,
    };
    let premultiplied = |channel: u8| ((u32::from(channel) * u32::from(color.alpha()) + 127) / 255) as u8;
    let pixel = [
        premultiplied(color.red()),
        premultiplied(color.green()),
        premultiplied(color.blue()),
        color.alpha(),
    ];
    let initial_data = D3D11_SUBRESOURCE_DATA {
        pSysMem: pixel.as_ptr().cast(),
        SysMemPitch: pixel.len() as u32,
        SysMemSlicePitch: 0,
    };
    let mut texture: Option<ID3D11Texture2D> = None;
    // SAFETY: The description and the initial data are complete, and the texture is written on success.
    unsafe {
        d3d11_device.CreateTexture2D(
            &raw const description,
            Some(&raw const initial_data),
            Some(&raw mut texture),
        )
    }?;
    // Another device sees what this one wrote into a shared texture only once its work is flushed.
    // SAFETY: The device is live.
    unsafe { d3d11_device.GetImmediateContext()?.Flush() };
    let texture = texture.ok_or_else(|| windows::core::Error::from(windows::Win32::Foundation::E_FAIL))?;
    // SAFETY: The texture is live, and made on the device the composition textures are checked for.
    let composition_texture = unsafe { device.CreateCompositionTexture(&texture) }?;
    // SAFETY: The texture is live.
    unsafe { composition_texture.SetAlphaMode(DXGI_ALPHA_MODE_PREMULTIPLIED) }?;
    Ok(composition_texture)
}

pub(super) struct DirectCompositionWindowServer {
    shared: Rc<Shared>,
}

impl DirectCompositionWindowServer {
    /// None where the main thread's Skia context does not paint with Direct3D 12.
    pub(super) fn create(raster: &RasterHost) -> Option<Rc<dyn WindowServer>> {
        let gpu = raster.window_server_gpu_device()?;
        // SAFETY: The host hands out live objects, which live for as long as the process.
        let gpu = unsafe {
            GpuDevice {
                adapter: IDXGIAdapter1::from_raw_borrowed(&gpu.adapter)?.clone(),
                queue: ID3D12CommandQueue::from_raw_borrowed(&gpu.queue)?.clone(),
                backend_context: gpu.backend_context,
            }
        };
        // SAFETY: The adapter is live.
        let dxgi_factory = match unsafe { gpu.adapter.GetParent::<IDXGIFactory2>() } {
            Ok(factory) => factory,
            Err(error) => {
                ak::warnln!("Compositor: Unable to reach the DXGI factory of the GPU: {error}");
                return None;
            }
        };
        let mut device = None;
        let mut device_showing_composition_textures = None;
        if device::make_d3d11_device_for_composition_textures(&gpu.adapter).is_some() {
            // SAFETY: A device without a rendering device of its own is asked for.
            let created = unsafe { DCompositionCreateDevice3::<_, IDCompositionDesktopDevice>(None::<&IUnknown>) }
                .and_then(|created| Ok((created.cast::<IDCompositionDevice4>()?, created)));
            match created {
                Ok((device4, created)) => {
                    device_showing_composition_textures = Some(device4);
                    device = Some(created);
                }
                Err(error) => ak::warnln!(
                    "Compositor: Unable to create a DirectComposition device that shows composition textures: {error}"
                ),
            }
        }
        let device = match device {
            Some(device) => device,
            // SAFETY: A device without a rendering device of its own is asked for.
            None => match unsafe { DCompositionCreateDevice2::<_, IDCompositionDesktopDevice>(None::<&IUnknown>) } {
                Ok(device) => device,
                Err(error) => {
                    ak::warnln!("Compositor: Unable to create a DirectComposition device: {error}");
                    return None;
                }
            },
        };
        Some(Rc::new(Self {
            shared: Rc::new(Shared {
                raster: raster.clone(),
                gpu,
                device,
                device_showing_composition_textures,
                dxgi_factory,
                is_to_let_go_since_commit: Cell::new(false),
                composition_textures_filled_with_colors: RefCell::new(HashMap::new()),
                nv12_video_composition_supported: Cell::new(None),
                p010_video_composition_supported: Cell::new(None),
                prepared_video_textures: RefCell::new(VecDeque::with_capacity(MAXIMUM_COUNT_OF_PREPARED_VIDEO_TEXTURES)),
                layers: RefCell::new(Vec::new()),
                holds_changes_off_screen: Cell::new(false),
            }),
        }))
    }
}

impl WindowServer for DirectCompositionWindowServer {
    fn compositing(&self) -> WindowServerCompositing {
        WindowServerCompositing {
            shows_tiles_of_painted_layers: self.shared.device_showing_composition_textures.is_some(),
            // DirectComposition has no backdrop filters, so those effects stay with the compositor.
            shows_extended_range_tiles: false,
            filters_what_is_below_layers: false,
        }
    }

    /// The window server reads a composition texture in no order with the GPU work that drew into it, unlike a swap
    /// chain, which this process copies surfaces into on its own queue.
    fn frame_hand_off(&self) -> FrameHandOff {
        if self.shared.device_showing_composition_textures.is_some() {
            FrameHandOff::OnceGpuWorkIsFinished
        } else {
            FrameHandOff::OnceGpuWorkIsScheduled
        }
    }

    fn create_remote_layer(&self) -> Option<Rc<dyn RemoteLayer>> {
        let layer = remote_layer::DirectCompositionRemoteLayer::create(&self.shared)?;
        let mut layers = self.shared.layers.borrow_mut();
        layers.retain(|layer| layer.strong_count() > 0);
        layers.push(layer.state_reference());
        drop(layers);
        self.shared.commit();
        Some(Rc::new(layer))
    }

    fn hold_changes_on_screen(&self) {
        self.shared.holds_changes_off_screen.set(true);
    }

    fn release_changes_held_off_screen(&self) {
        self.shared.holds_changes_off_screen.set(false);
        let layers: Vec<_> = self.shared.layers.borrow().iter().filter_map(Weak::upgrade).collect();
        self.shared.layers.borrow_mut().retain(|layer| layer.strong_count() > 0);
        for layer in layers {
            layer.borrow_mut().show_changes();
        }
        self.shared.commit();
    }
}

/// The `ID3D11Device` to make the textures on that the window server shows as they are, which are then shared with the
/// Skia context on the adapter, or null where it cannot show any. The device lives for as long as the thread does.
///
/// # Safety
///
/// `adapter` must be a live `IDXGIAdapter1`.
pub unsafe fn d3d11_device(adapter: *mut c_void) -> *mut c_void {
    // SAFETY: The caller passes a live adapter.
    let Some(adapter) = (unsafe { IDXGIAdapter1::from_raw_borrowed(&adapter) }) else {
        return std::ptr::null_mut();
    };
    device::make_d3d11_device_for_composition_textures(adapter).map_or(std::ptr::null_mut(), |device| device.as_raw())
}
