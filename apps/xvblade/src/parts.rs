// SPDX-License-Identifier: GPL-3.0-or-later
//! Split XISOs: name.1.iso, name.2.iso, ..., the image cut into files FATX can
//! hold, one after the other.

use crate::sys::FileAt;
use std::fs::File;
use std::io;
use std::path::{Path, PathBuf};

/// A part's size, XISO or CCI: 4080 MiB, as Repackinator's. Below FATX's 4 GiB
/// also when rounded up to clusters.
#[allow(dead_code)] // xvbx's
pub const PART_SIZE: u64 = 0xFF00_0000;

/// Where the game data may start: XISO/CCI, then a redump image's game
/// partition: XGD1 (Xbox), XGD2 and XGD3 (Xbox 360).
pub const GAME_DATA: [u64; 4] = [0, 0x1830_0000, 0x0FD9_0000, 0x0208_0000];

/// An image's files in order, with their sizes.
pub struct Parts(Vec<(File, u64)>);

impl Parts {
    pub fn open(paths: &[PathBuf]) -> io::Result<Parts> {
        let open = |p: &PathBuf| {
            let file = File::open(p)?;
            let size = file.metadata()?.len();
            Ok((file, size))
        };
        paths.iter().map(open).collect::<io::Result<_>>().map(Parts)
    }

    #[allow(dead_code)] // xvbx's
    pub fn size(&self) -> u64 {
        self.0.iter().map(|p| p.1).sum()
    }

    /// Calls f(file, offset in it, length, bytes before it) for each part of a range.
    pub fn each(&self, mut off: u64, len: u64, f: &mut dyn FnMut(&File, u64, u64, u64) -> io::Result<()>) -> io::Result<()> {
        let mut at = 0;
        for (file, size) in &self.0 {
            if at == len {
                break;
            }
            if off >= *size {
                off -= size;
                continue;
            }
            let n = (len - at).min(size - off);
            f(file, off, n, at)?;
            (at, off) = (at + n, 0);
        }
        if at < len {
            return Err(io::ErrorKind::UnexpectedEof.into());
        }
        Ok(())
    }

    pub fn read_at(&self, buf: &mut [u8], off: u64) -> io::Result<()> {
        self.each(off, buf.len() as u64, &mut |file, o, n, at| file.read_exact_at(&mut buf[at as usize..(at + n) as usize], o))
    }
}

/// Whether the files numbered from 2 on continue an image. If one is an image
/// itself they do not: "Game v1.1.iso" and "Game v1.2.iso" are two games.
pub fn continues<'a>(mut later: impl Iterator<Item = &'a Path>) -> bool {
    !later.any(|path| {
        File::open(path).is_ok_and(|file| {
            GAME_DATA.iter().any(|base| {
                let mut magic = [0u8; 20];
                file.read_exact_at(&mut magic, base + 0x10000).is_ok() && &magic == b"MICROSOFT*XBOX*MEDIA"
            })
        })
    })
}
