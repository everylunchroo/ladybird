/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A surface that DirectComposition shows as it is, as the content of visuals: a texture of a Direct3D 11 device, which
//! its composition texture is made of, shared with the Direct3D 12 device that Skia paints with.

use super::device::d3d11_device_holds_released_texture;
use crate::cpp_object::CppObject;
use std::cell::{Cell, RefCell};
use std::ffi::c_void;
use std::rc::Rc;
use windows::Win32::Graphics::Direct3D11::{ID3D11Fence, ID3D11Texture2D};
use windows::Win32::Graphics::DirectComposition::{IDCompositionDevice4, IDCompositionTexture, IDCompositionVisual2};
use windows::Win32::Graphics::Dxgi::Common::{DXGI_ALPHA_MODE, DXGI_ALPHA_MODE_IGNORE, DXGI_ALPHA_MODE_PREMULTIPLIED};
use windows::core::{IUnknown, Interface};

/// A visual in no tree that has the composition texture as its content, which holds the texture for the window server.
///
/// The window server takes hold of the memory of a composition texture as the texture becomes the content of a first
/// visual, and lets go of it a few of its frames after the last visual stopped having it. Where it takes hold of memory
/// that it still holds, through the same composition texture or another one of that memory, it leaks a reference to it
/// for as long as it runs, and walks all it ever leaked in each of its frames, so that the whole desktop slows down. A
/// page that goes back and forth between two states shows the same surfaces again that soon in every frame. So what may
/// be shown again stays held meanwhile, and memory has a single composition texture.
pub(super) fn create_visual_holding(
    device: &IDCompositionDevice4,
    texture: &IDCompositionTexture,
) -> windows::core::Result<IDCompositionVisual2> {
    // SAFETY: The device and the texture are live.
    unsafe {
        let visual = device.CreateVisual()?;
        visual.SetContent(texture)?;
        Ok(visual)
    }
}

/// The device of a window server that shows surfaces as they are.
pub(super) struct DeviceShowingCompositionTextures {
    pub device: IDCompositionDevice4,
    /// Whether the window server was told to let go of a composition texture since the latest commit.
    pub lets_go_with_next_commit: Cell<bool>,
}

impl DeviceShowingCompositionTextures {
    pub fn new(device: IDCompositionDevice4) -> Rc<Self> {
        Rc::new(Self {
            device,
            lets_go_with_next_commit: Cell::new(false),
        })
    }
}

/// Shows a whole surface as the content of visuals. A visual that shows only a part of the surface clips the rest.
///
/// All visuals that show a surface at the same time have to share one composition texture: With two of them, the window
/// server allocates the size of the surface each time it changes, and keeps that even once this process has ended.
struct CompositionTexture {
    device: Rc<DeviceShowingCompositionTextures>,
    texture: IDCompositionTexture,
    alpha_mode: Cell<DXGI_ALPHA_MODE>,
    count_of_visuals_that_need_blending: Cell<usize>,
    holder: IDCompositionVisual2,
    is_held: Cell<bool>,
}

impl Drop for CompositionTexture {
    fn drop(&mut self) {
        self.device.lets_go_with_next_commit.set(true);
    }
}

/// A composition texture as the content of one visual, which holds this for as long as it shows the texture.
pub(super) struct ShownTexture {
    composition_texture: Rc<CompositionTexture>,
    needs_blending: bool,
}

impl ShownTexture {
    fn new(composition_texture: Rc<CompositionTexture>, needs_blending: bool) -> windows::core::Result<Self> {
        if needs_blending {
            let count = &composition_texture.count_of_visuals_that_need_blending;
            count.set(count.get() + 1);
        }
        let shown = Self {
            composition_texture,
            needs_blending,
        };
        shown.composition_texture.update_alpha_mode()?;
        Ok(shown)
    }

    pub(super) fn texture(&self) -> &IDCompositionTexture {
        &self.composition_texture.texture
    }
}

impl Drop for ShownTexture {
    fn drop(&mut self) {
        if self.needs_blending {
            let count = &self.composition_texture.count_of_visuals_that_need_blending;
            count.set(count.get() - 1);
            if let Err(error) = self.composition_texture.update_alpha_mode() {
                ak::warnln!("Compositor: Unable to stop blending a surface: {error}");
            }
        }
    }
}

impl CompositionTexture {
    /// The alpha mode is one for all visuals that show the surface, even those of a window that keeps an earlier frame.
    /// A change takes effect with the next commit.
    fn update_alpha_mode(&self) -> windows::core::Result<()> {
        let alpha_mode = if self.count_of_visuals_that_need_blending.get() > 0 {
            DXGI_ALPHA_MODE_PREMULTIPLIED
        } else {
            DXGI_ALPHA_MODE_IGNORE
        };
        if self.alpha_mode.get() != alpha_mode {
            // SAFETY: The texture is live.
            unsafe { self.texture.SetAlphaMode(alpha_mode) }?;
            self.alpha_mode.set(alpha_mode);
        }
        Ok(())
    }

    /// Has the window server keep hold of the texture, which is about to become the content of one more visual.
    fn hold(&self) -> windows::core::Result<()> {
        if !self.is_held.get() {
            // SAFETY: The visual and the texture are live.
            unsafe { self.holder.SetContent(&self.texture) }?;
            self.is_held.set(true);
        }
        Ok(())
    }

    /// Has the window server let go of a texture that no visual shows, once that is committed.
    fn let_go(&self) {
        if self.is_held.replace(false) {
            // SAFETY: The visual is live.
            let _ = unsafe { self.holder.SetContent(None::<&IUnknown>) };
            self.device.lets_go_with_next_commit.set(true);
        }
    }

    /// A composition texture has no fence for as long as any visual has it as its content, even a visual that is no
    /// longer in the tree. Once none does, and that is committed, it has a fence that reaches the value it gives once
    /// the window server has stopped reading it. One that became the content of a visual reads as before until that is
    /// committed.
    fn may_be_read_by_window_server(&self) -> bool {
        if self.is_held.get() {
            return true;
        }
        let mut value_once_available = 0;
        // SAFETY: The texture is live, and writes the value its fence reaches once it is available.
        let fence = unsafe {
            self.texture
                .GetAvailableFence::<ID3D11Fence>(&raw mut value_once_available)
        };
        let Ok(fence) = fence else {
            return true;
        };
        // SAFETY: The fence is live.
        let completed_value = unsafe { fence.GetCompletedValue() };
        completed_value < value_once_available
    }
}

pub struct SharedTexture {
    // Made on the Direct3D 11 device that the composition textures are checked for.
    texture: ID3D11Texture2D,
    // The `Gfx::D3DSharedTexture` that owns the texture as Skia's device opened it.
    _owner: CppObject,
    composition_textures: RefCell<Vec<Rc<CompositionTexture>>>,
}

impl Drop for SharedTexture {
    fn drop(&mut self) {
        d3d11_device_holds_released_texture();
    }
}

impl SharedTexture {
    /// # Safety
    ///
    /// `texture` must be a live `ID3D11Texture2D` made on the device from `d3d11_device`, or null.
    pub unsafe fn new(texture: *mut c_void, owner: CppObject) -> Option<Self> {
        Some(Self {
            // SAFETY: The caller lends a live texture, of which this takes a reference of its own.
            texture: unsafe { ID3D11Texture2D::from_raw_borrowed(&texture) }?.clone(),
            _owner: owner,
            composition_textures: RefCell::new(Vec::new()),
        })
    }

    /// Shows the surface in a visual, which needs blending unless every pixel it shows is opaque. Whoever does so calls
    /// `PresentableSurface::did_stop_showing_in_window_server` once the visual shows something else.
    pub(super) fn show_in_visual(
        &self,
        needs_blending: bool,
        device: &Rc<DeviceShowingCompositionTextures>,
    ) -> Option<ShownTexture> {
        self.composition_texture(device)
            .and_then(|composition_texture| ShownTexture::new(composition_texture, needs_blending))
            .inspect_err(|error| ak::warnln!("Compositor: Unable to show a surface by a composition texture: {error}"))
            .ok()
    }

    fn composition_texture(
        &self,
        device: &Rc<DeviceShowingCompositionTextures>,
    ) -> windows::core::Result<Rc<CompositionTexture>> {
        let mut composition_textures = self.composition_textures.borrow_mut();
        if let Some(composition_texture) = composition_textures
            .iter()
            .find(|composition_texture| Rc::ptr_eq(&composition_texture.device, device))
        {
            composition_texture.hold()?;
            return Ok(composition_texture.clone());
        }
        composition_textures.retain(|composition_texture| {
            Rc::strong_count(composition_texture) > 1 || composition_texture.may_be_read_by_window_server()
        });
        // A composition texture made of the Direct3D 12 resource itself shows nothing, so it is made of the texture of
        // the Direct3D 11 device.
        // SAFETY: The texture is live, and was made on the device the composition textures are checked for.
        let texture = unsafe {
            let texture = device.device.CreateCompositionTexture(&self.texture)?;
            texture.SetAlphaMode(DXGI_ALPHA_MODE_PREMULTIPLIED)?;
            texture
        };
        let holder = create_visual_holding(&device.device, &texture)?;
        let composition_texture = Rc::new(CompositionTexture {
            device: device.clone(),
            texture,
            alpha_mode: Cell::new(DXGI_ALPHA_MODE_PREMULTIPLIED),
            count_of_visuals_that_need_blending: Cell::new(0),
            holder,
            is_held: Cell::new(true),
        });
        composition_textures.push(composition_texture.clone());
        Ok(composition_texture)
    }

    /// Has the window servers let go of the surface where no visual shows it.
    pub fn let_go_unless_shown(&self) {
        for composition_texture in self.composition_textures.borrow().iter() {
            if Rc::strong_count(composition_texture) == 1 {
                composition_texture.let_go();
            }
        }
    }

    pub fn may_be_read_by_window_server(&self) -> bool {
        self.composition_textures
            .borrow()
            .iter()
            .any(|composition_texture| composition_texture.may_be_read_by_window_server())
    }
}

#[cfg(test)]
mod tests {
    use super::super::create_texture_filled_with;
    use super::super::device::make_d3d11_device_for_composition_textures;
    use super::*;
    use crate::cpp_object::FfiCppObject;
    use libgfx_rust::Color;
    use windows::Win32::Graphics::DirectComposition::DCompositionCreateDevice3;
    use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, IDXGIFactory1};

    unsafe extern "C" fn destroy_nothing(_: *mut c_void) {}

    /// None where this machine has no GPU that the window server shows composition textures of.
    fn device() -> Option<Rc<DeviceShowingCompositionTextures>> {
        // SAFETY: A factory, its first adapter and a device without a rendering device of its own are asked for.
        unsafe {
            let adapter = CreateDXGIFactory1::<IDXGIFactory1>().ok()?.EnumAdapters1(0).ok()?;
            make_d3d11_device_for_composition_textures(&adapter)?;
            let device = DCompositionCreateDevice3::<_, IDCompositionDevice4>(None::<&IUnknown>).ok()?;
            Some(DeviceShowingCompositionTextures::new(device))
        }
    }

    fn shared_texture() -> SharedTexture {
        let texture = create_texture_filled_with(Color::TRANSPARENT).expect("a texture of one pixel");
        let owner = FfiCppObject {
            object: std::ptr::NonNull::dangling().as_ptr(),
            destroy: Some(destroy_nothing),
        };
        // SAFETY: The texture is live and made on the device, and destroying the owner does nothing.
        unsafe { SharedTexture::new(texture.as_raw(), CppObject::adopt(owner).unwrap()) }.unwrap()
    }

    #[test]
    fn surface_has_one_composition_texture_for_all_visuals_of_a_window_server() {
        let (Some(device), Some(other_device)) = (device(), device()) else {
            return;
        };
        let surface = shared_texture();
        let show = |needs_blending, device| surface.show_in_visual(needs_blending, device).unwrap();
        let first = show(true, &device);
        let second = show(false, &device);
        assert!(Rc::ptr_eq(&first.composition_texture, &second.composition_texture));
        // The first visual may show pixels that are not opaque.
        assert_eq!(
            first.composition_texture.alpha_mode.get(),
            DXGI_ALPHA_MODE_PREMULTIPLIED
        );
        drop(first);
        assert_eq!(second.composition_texture.alpha_mode.get(), DXGI_ALPHA_MODE_IGNORE);
        let elsewhere = show(true, &other_device);
        assert!(!Rc::ptr_eq(&second.composition_texture, &elsewhere.composition_texture));
    }

    #[test]
    fn hidden_surface_stays_held_and_is_shown_again_by_the_same_composition_texture() {
        let Some(device) = device() else {
            return;
        };
        let surface = shared_texture();
        let show = || surface.show_in_visual(true, &device).unwrap();
        let address_shown_first = Rc::as_ptr(&show().composition_texture);
        assert!(surface.may_be_read_by_window_server());
        assert!(!device.lets_go_with_next_commit.get());
        assert_eq!(address_shown_first, Rc::as_ptr(&show().composition_texture));
    }

    #[test]
    fn surface_is_let_go_of_only_once_no_visual_shows_it() {
        let Some(device) = device() else {
            return;
        };
        let surface = shared_texture();
        let show = || surface.show_in_visual(true, &device).unwrap();
        let shown = show();
        // SAFETY: The device is live.
        unsafe { device.device.Commit() }.expect("a commit");
        surface.let_go_unless_shown();
        assert!(shown.composition_texture.is_held.get());
        drop(shown);
        surface.let_go_unless_shown();
        assert!(device.lets_go_with_next_commit.get());
        // The window server hears of it with the next commit, and until then may read the surface.
        assert!(surface.may_be_read_by_window_server());
        assert!(show().composition_texture.is_held.get());
    }
}
