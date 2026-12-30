/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Hardware-decoded video surfaces shown directly as DirectComposition composition textures, without copying or
//! sampling them through Skia.

use super::device;
use crate::window_server::VideoColorMetadata;
use libgfx_rust::IntSize;
use libmedia_rust::color::coding_independent_code_points::{
    ColorPrimaries, MatrixCoefficients, TransferCharacteristics, VideoFullRangeFlag, color_primaries_from_code_point,
    matrix_coefficients_from_code_point, transfer_characteristics_from_code_point,
    video_full_range_flag_from_code_point,
};
use libmedia_rust::video_surface::VideoSurface;
use std::ffi::c_void;
use windows::Win32::Foundation::HANDLE;
use windows::Win32::Graphics::Direct2D::Common::D2D_RECT_U;
use windows::Win32::Graphics::Direct3D11::{D3D11_TEXTURE2D_DESC, ID3D11Device1, ID3D11Fence, ID3D11Texture2D};
use windows::Win32::Graphics::DirectComposition::{IDCompositionDevice4, IDCompositionTexture};
use windows::Win32::Graphics::Dxgi::Common::{
    DXGI_ALPHA_MODE_IGNORE, DXGI_COLOR_SPACE_TYPE, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601,
    DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020,
    DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709,
    DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020, DXGI_FORMAT_NV12, DXGI_FORMAT_P010,
};
use windows::core::{IUnknown, Interface};

/// Maps the CICP metadata of an SDR YCbCr video frame to the matching DXGI color space, or returns `None` for HDR or
/// unsupported color descriptions so Skia handles tone-mapping / conversion.
pub(super) fn dxgi_color_space_of(color: &VideoColorMetadata) -> Option<DXGI_COLOR_SPACE_TYPE> {
    if color.holds_high_dynamic_range() {
        return None;
    }

    let primaries = color_primaries_from_code_point(u64::from(color.color_primaries));
    if !matches!(
        primaries,
        ColorPrimaries::BT709
            | ColorPrimaries::Unspecified
            | ColorPrimaries::BT470BG
            | ColorPrimaries::BT601
            | ColorPrimaries::BT2020
    ) {
        return None;
    }

    let transfer = transfer_characteristics_from_code_point(u64::from(color.transfer_characteristics));
    if !matches!(
        transfer,
        TransferCharacteristics::BT709
            | TransferCharacteristics::Unspecified
            | TransferCharacteristics::BT601
            | TransferCharacteristics::SRGB
            | TransferCharacteristics::BT2020BitDepth10
            | TransferCharacteristics::BT2020BitDepth12
    ) {
        return None;
    }

    let full_range = match video_full_range_flag_from_code_point(u64::from(color.video_full_range_flag)) {
        VideoFullRangeFlag::Full => true,
        VideoFullRangeFlag::Studio | VideoFullRangeFlag::Unspecified => false,
        VideoFullRangeFlag::Unknown => return None,
    };

    let matrix = matrix_coefficients_from_code_point(u64::from(color.matrix_coefficients));
    match (matrix, full_range) {
        (MatrixCoefficients::BT709 | MatrixCoefficients::Unspecified, false) => {
            Some(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)
        }
        (MatrixCoefficients::BT709 | MatrixCoefficients::Unspecified, true) => {
            Some(DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709)
        }
        (MatrixCoefficients::BT470BG | MatrixCoefficients::BT601, false) => {
            Some(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601)
        }
        (MatrixCoefficients::BT470BG | MatrixCoefficients::BT601, true) => {
            Some(DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601)
        }
        (MatrixCoefficients::BT2020NonConstantLuminance, false) => Some(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020),
        (MatrixCoefficients::BT2020NonConstantLuminance, true) => Some(DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020),
        _ => None,
    }
}

pub(super) enum CreateVideoCompositionTextureError {
    Windows {
        error: windows::core::Error,
        failed_in_set_source_rect: bool,
    },
    InvalidSurface(&'static str),
}

/// An opened D3D11 view of a decoder's shared NV12/P010 texture wrapped in a DirectComposition composition texture.
pub(super) struct VideoCompositionTexture {
    // Drop the composition texture before the underlying D3D11 texture so DComp releases its reference first.
    composition_texture: IDCompositionTexture,
    _d3d11_texture: ID3D11Texture2D,
}

impl Drop for VideoCompositionTexture {
    fn drop(&mut self) {
        device::d3d11_device_holds_released_texture();
    }
}

impl VideoCompositionTexture {
    pub(super) fn create(
        device4: &IDCompositionDevice4,
        d3d11_device1: &ID3D11Device1,
        surface: &VideoSurface,
        shown_size: IntSize,
        color_space: DXGI_COLOR_SPACE_TYPE,
    ) -> Result<Self, CreateVideoCompositionTextureError> {
        let surface_size = surface.size();
        let Ok(expected_width) = u32::try_from(surface_size.width()) else {
            return Err(CreateVideoCompositionTextureError::InvalidSurface(
                "video surface has negative width",
            ));
        };
        let Ok(expected_height) = u32::try_from(surface_size.height()) else {
            return Err(CreateVideoCompositionTextureError::InvalidSurface(
                "video surface has negative height",
            ));
        };
        let Ok(shown_width) = u32::try_from(shown_size.width) else {
            return Err(CreateVideoCompositionTextureError::InvalidSurface(
                "shown video size has negative width",
            ));
        };
        let Ok(shown_height) = u32::try_from(shown_size.height) else {
            return Err(CreateVideoCompositionTextureError::InvalidSurface(
                "shown video size has negative height",
            ));
        };
        if shown_width == 0 || shown_height == 0 || shown_width > expected_width || shown_height > expected_height {
            return Err(CreateVideoCompositionTextureError::InvalidSurface(
                "shown video size does not fit in surface",
            ));
        }

        let handle = HANDLE(surface.shared_texture_handle().0.as_raw() as *mut c_void);
        if handle.is_invalid() {
            return Err(CreateVideoCompositionTextureError::InvalidSurface(
                "shared video texture handle is invalid",
            ));
        }

        // SAFETY: `d3d11_device1` is live, and `handle` is an NT shared handle owned by `surface`.
        let d3d11_texture: ID3D11Texture2D = unsafe { d3d11_device1.OpenSharedResource1(handle) }.map_err(|error| {
            CreateVideoCompositionTextureError::Windows {
                error,
                failed_in_set_source_rect: false,
            }
        })?;

        let mut desc = D3D11_TEXTURE2D_DESC::default();
        // SAFETY: `d3d11_texture` is live, and `GetDesc` writes into `desc`.
        unsafe { d3d11_texture.GetDesc(&raw mut desc) };

        let expected_format = if surface.bit_depth() > 8 {
            DXGI_FORMAT_P010
        } else {
            DXGI_FORMAT_NV12
        };
        if desc.MipLevels != 1
            || desc.ArraySize != 1
            || desc.SampleDesc.Count != 1
            || desc.Width != expected_width
            || desc.Height != expected_height
            || desc.Format != expected_format
        {
            device::d3d11_device_holds_released_texture();
            return Err(CreateVideoCompositionTextureError::InvalidSurface(
                "opened D3D11 video texture does not match VideoSurface description",
            ));
        }

        let unknown: IUnknown = d3d11_texture.cast().map_err(|error| {
            device::d3d11_device_holds_released_texture();
            CreateVideoCompositionTextureError::Windows {
                error,
                failed_in_set_source_rect: false,
            }
        })?;

        // SAFETY: `device4` and `unknown` (opened on the D3D11 device checked for composition textures) are live.
        let composition_texture = unsafe { device4.CreateCompositionTexture(&unknown) }.map_err(|error| {
            device::d3d11_device_holds_released_texture();
            CreateVideoCompositionTextureError::Windows {
                error,
                failed_in_set_source_rect: false,
            }
        })?;

        // SAFETY: `composition_texture` is live.
        unsafe { composition_texture.SetAlphaMode(DXGI_ALPHA_MODE_IGNORE) }.map_err(|error| {
            device::d3d11_device_holds_released_texture();
            CreateVideoCompositionTextureError::Windows {
                error,
                failed_in_set_source_rect: false,
            }
        })?;

        // SAFETY: `composition_texture` is live.
        unsafe { composition_texture.SetColorSpace(color_space) }.map_err(|error| {
            device::d3d11_device_holds_released_texture();
            CreateVideoCompositionTextureError::Windows {
                error,
                failed_in_set_source_rect: false,
            }
        })?;

        let source_rect = D2D_RECT_U {
            left: 0,
            top: 0,
            right: shown_width,
            bottom: shown_height,
        };
        // SAFETY: `composition_texture` is live, and `source_rect` is read during the call.
        unsafe { composition_texture.SetSourceRect(&raw const source_rect) }.map_err(|error| {
            device::d3d11_device_holds_released_texture();
            CreateVideoCompositionTextureError::Windows {
                error,
                failed_in_set_source_rect: true,
            }
        })?;

        Ok(Self {
            composition_texture,
            _d3d11_texture: d3d11_texture,
        })
    }

    pub(super) fn texture(&self) -> &IDCompositionTexture {
        &self.composition_texture
    }

    pub(super) fn may_be_read_by_window_server(&self) -> bool {
        let mut value_once_available = 0;
        // SAFETY: The texture is live, and writes the value its fence reaches once it is available.
        let fence = unsafe {
            self.composition_texture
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

#[cfg(test)]
mod tests {
    use super::*;
    use crate::window_server::{TRANSFER_CHARACTERISTICS_HLG, TRANSFER_CHARACTERISTICS_SMPTE_ST_2084};

    fn color_metadata(primaries: u8, transfer: u8, matrix: u8, full_range: u8) -> VideoColorMetadata {
        VideoColorMetadata {
            color_primaries: primaries,
            transfer_characteristics: transfer,
            matrix_coefficients: matrix,
            video_full_range_flag: full_range,
            ..Default::default()
        }
    }

    #[test]
    fn maps_supported_sdr_color_spaces() {
        assert_eq!(
            dxgi_color_space_of(&color_metadata(1, 1, 1, 0)),
            Some(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)
        );
        assert_eq!(
            dxgi_color_space_of(&color_metadata(2, 2, 2, 2)),
            Some(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)
        );
        assert_eq!(
            dxgi_color_space_of(&color_metadata(1, 13, 1, 1)),
            Some(DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709)
        );
        assert_eq!(
            dxgi_color_space_of(&color_metadata(6, 6, 6, 0)),
            Some(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601)
        );
        assert_eq!(
            dxgi_color_space_of(&color_metadata(5, 1, 5, 1)),
            Some(DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601)
        );
        assert_eq!(
            dxgi_color_space_of(&color_metadata(9, 14, 9, 0)),
            Some(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020)
        );
        assert_eq!(
            dxgi_color_space_of(&color_metadata(9, 15, 9, 1)),
            Some(DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020)
        );
    }

    #[test]
    fn rejects_hdr_and_unsupported_color_spaces() {
        assert_eq!(
            dxgi_color_space_of(&color_metadata(9, TRANSFER_CHARACTERISTICS_SMPTE_ST_2084, 9, 0)),
            None
        );
        assert_eq!(
            dxgi_color_space_of(&color_metadata(9, TRANSFER_CHARACTERISTICS_HLG, 9, 0)),
            None
        );
        // Identity (RGB) matrix is not YCbCr.
        assert_eq!(dxgi_color_space_of(&color_metadata(1, 1, 0, 1)), None);
        // Display P3 primaries (12) are not in the validated set.
        assert_eq!(dxgi_color_space_of(&color_metadata(12, 13, 1, 0)), None);
        // Linear transfer (8) is not in the validated set.
        assert_eq!(dxgi_color_space_of(&color_metadata(1, 8, 1, 0)), None);
        // Unknown range (3) is rejected.
        assert_eq!(dxgi_color_space_of(&color_metadata(1, 1, 1, 3)), None);
    }
}
