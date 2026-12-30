/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The text of one code point, which the platforms match fallback fonts for.

/// The UTF-16 code units of a code point, optionally followed by a BMP variation selector, which can also be a
/// surrogate.
pub(super) struct CodePointText {
    code_units: [u16; 3],
    length: usize,
}

impl CodePointText {
    pub(super) fn new(code_point: u32) -> Self {
        if code_point < 0x10000 {
            Self {
                code_units: [code_point as u16, 0, 0],
                length: 1,
            }
        } else {
            Self {
                code_units: [
                    0xD800 + ((code_point - 0x10000) >> 10) as u16,
                    0xDC00 + ((code_point - 0x10000) & 0x3FF) as u16,
                    0,
                ],
                length: 2,
            }
        }
    }

    #[cfg(any(feature = "direct-write", test))]
    pub(super) fn with_variation_selector(code_point: u32, variation_selector: u16) -> Self {
        let mut text = Self::new(code_point);
        text.code_units[text.length] = variation_selector;
        text.length += 1;
        text
    }

    pub(super) fn code_units(&self) -> &[u16] {
        &self.code_units[..self.length]
    }

    /// The text from a position on, or nothing if the position is past the text.
    #[cfg(any(feature = "direct-write", test))]
    pub(super) fn text_from(&self, position: u32) -> &[u16] {
        self.code_units().get(position as usize..).unwrap_or_default()
    }

    /// The text before a position, or nothing if the position is past the end of the text.
    #[cfg(any(feature = "direct-write", test))]
    pub(super) fn text_before(&self, position: u32) -> &[u16] {
        self.code_units().get(..position as usize).unwrap_or_default()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_code_point_is_one_or_two_code_units() {
        assert_eq!(CodePointText::new(0x41).code_units(), [0x41]);
        assert_eq!(CodePointText::new(0xD800).code_units(), [0xD800]);
        assert_eq!(CodePointText::new(0xFFFF).code_units(), [0xFFFF]);
        assert_eq!(CodePointText::new(0x10000).code_units(), [0xD800, 0xDC00]);
        assert_eq!(CodePointText::new(0x1F600).code_units(), [0xD83D, 0xDE00]);
        assert_eq!(CodePointText::new(0x10FFFF).code_units(), [0xDBFF, 0xDFFF]);
    }

    #[test]
    fn a_position_splits_the_text() {
        let text = CodePointText::new(0x1F600);
        assert_eq!(text.text_from(0), [0xD83D, 0xDE00]);
        assert_eq!(text.text_from(1), [0xDE00]);
        assert_eq!(text.text_from(2), []);
        assert_eq!(text.text_from(u32::MAX), []);
        assert_eq!(text.text_before(0), []);
        assert_eq!(text.text_before(1), [0xD83D]);
        assert_eq!(text.text_before(2), [0xD83D, 0xDE00]);
        assert_eq!(text.text_before(3), []);
    }

    #[test]
    fn variation_selector_appends_one_code_unit() {
        let bmp = CodePointText::with_variation_selector(0x2764, 0xFE0F);
        assert_eq!(bmp.code_units(), [0x2764, 0xFE0F]);
        assert_eq!(bmp.text_from(1), [0xFE0F]);
        assert_eq!(bmp.text_before(2), [0x2764, 0xFE0F]);

        let supplementary = CodePointText::with_variation_selector(0x1F600, 0xFE0E);
        assert_eq!(supplementary.code_units(), [0xD83D, 0xDE00, 0xFE0E]);
        assert_eq!(supplementary.text_from(2), [0xFE0E]);
        assert_eq!(supplementary.text_before(3), [0xD83D, 0xDE00, 0xFE0E]);
    }
}
