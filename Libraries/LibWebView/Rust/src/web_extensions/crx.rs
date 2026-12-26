/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A .crx file, as Chromium packs an extension: a header with its signatures, and then a ZIP archive.
//! https://chromium.googlesource.com/chromium/src/+/main/components/crx_file/crx3.proto
//!
//! The signatures in the header are not checked, so what is left is an unsigned package, which the user has to allow
//! and to approve as any other.
// shortcut: no check of the Chrome Web Store's signature, so a .crx is never a signed package. Verify the header's
//           proofs before a .crx may install without "Allow unsigned extensions".

use super::zip_archive::ArchiveError;

const MAGIC: &[u8] = b"Cr24";

/// The ZIP archive of a package. A package that is not a .crx file is given back as it is.
pub(super) fn into_zip_archive(mut package: Vec<u8>) -> Result<Vec<u8>, ArchiveError> {
    if !package.starts_with(MAGIC) {
        return Ok(package);
    }
    let cut_off = || ArchiveError::Invalid("the .crx header is cut off");
    let field = |index: usize| {
        let offset = MAGIC.len() + index * 4;
        let bytes = package.get(offset..offset + 4)?;
        usize::try_from(u32::from_le_bytes(bytes.try_into().ok()?)).ok()
    };
    // What follows the version is the length of the header in version 3, and the lengths of the public key and of the
    // signature in version 2.
    let archive_offset = match field(0).ok_or_else(cut_off)? {
        2 => field(1)
            .zip(field(2))
            .and_then(|(key, signature)| 16usize.checked_add(key)?.checked_add(signature)),
        3 => field(1).and_then(|header| 12usize.checked_add(header)),
        _ => return Err(ArchiveError::Unsupported("a .crx version other than 2 and 3")),
    };
    match archive_offset {
        Some(offset) if offset <= package.len() => Ok(package.split_off(offset)),
        _ => Err(cut_off()),
    }
}

#[cfg(test)]
pub(super) mod tests {
    use super::*;

    pub(in super::super) fn crx3_of(archive: &[u8]) -> Vec<u8> {
        let header = b"not a header that is read";
        let mut package = b"Cr24".to_vec();
        package.extend_from_slice(&3u32.to_le_bytes());
        package.extend_from_slice(&(header.len() as u32).to_le_bytes());
        package.extend_from_slice(header);
        package.extend_from_slice(archive);
        package
    }

    fn crx2_of(archive: &[u8]) -> Vec<u8> {
        let mut package = b"Cr24".to_vec();
        package.extend_from_slice(&2u32.to_le_bytes());
        package.extend_from_slice(&3u32.to_le_bytes());
        package.extend_from_slice(&2u32.to_le_bytes());
        package.extend_from_slice(b"keysg");
        package.extend_from_slice(archive);
        package
    }

    #[test]
    fn other_packages_stay_as_they_are() {
        assert_eq!(
            into_zip_archive(b"PK\x03\x04 archive".to_vec()).unwrap(),
            b"PK\x03\x04 archive"
        );
        assert_eq!(into_zip_archive(Vec::new()).unwrap(), b"");
    }

    #[test]
    fn the_header_of_either_version_is_taken_off() {
        assert_eq!(into_zip_archive(crx3_of(b"PK archive")).unwrap(), b"PK archive");
        assert_eq!(into_zip_archive(crx2_of(b"PK archive")).unwrap(), b"PK archive");
    }

    #[test]
    fn headers_that_end_early_are_refused() {
        let cut_off = ArchiveError::Invalid("the .crx header is cut off");
        assert_eq!(into_zip_archive(b"Cr24".to_vec()).unwrap_err(), cut_off);
        assert_eq!(into_zip_archive(b"Cr24\x03\0\0\0\x04\0".to_vec()).unwrap_err(), cut_off);
        let complete = crx3_of(b"");
        assert_eq!(
            into_zip_archive(complete[..complete.len() - 1].to_vec()).unwrap_err(),
            cut_off
        );
        assert_eq!(into_zip_archive(crx2_of(b"")[..20].to_vec()).unwrap_err(), cut_off);
        // The lengths of a version 2 header that add up to more than fits in a u32.
        let mut long = crx2_of(b"");
        long[8..16].fill(0xff);
        assert_eq!(into_zip_archive(long).unwrap_err(), cut_off);
    }

    #[test]
    fn other_versions_are_refused() {
        let mut package = crx3_of(b"PK archive");
        package[4] = 4;
        assert!(matches!(
            into_zip_archive(package).unwrap_err(),
            ArchiveError::Unsupported(_)
        ));
    }
}
