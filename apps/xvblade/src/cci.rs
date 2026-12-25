// SPDX-License-Identifier: GPL-3.0-or-later
//! Reading CCI images (Team-Resurgent libCCI FORMAT.md): every 2048-byte
//! sector is stored raw or as one LZ4 block, found through an index at the end
//! of the file. A split image is name.1.cci, name.2.cci, ..., each a complete
//! CCI holding the next run of sectors.

use crate::lz4;
use crate::sys::FileAt;
use std::fs::File;
use std::io;
use std::path::PathBuf;

pub const SECTOR: u64 = 2048;
const MAGIC: &[u8; 4] = b"CCIM";

fn bad(what: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, what.to_string())
}

/// The sectors a part holds, from its header. Fails unless the file is a
/// whole CCI: one still being copied in is not served yet.
pub fn part_sectors(file: &File) -> io::Result<u64> {
    let mut h = [0u8; 32];
    file.read_exact_at(&mut h, 0)?;
    let u32_at = |o: usize| u32::from_le_bytes(h[o..o + 4].try_into().unwrap());
    let u64_at = |o: usize| u64::from_le_bytes(h[o..o + 8].try_into().unwrap());
    if &h[0..4] != MAGIC || u32_at(4) != 32 || u32_at(24) != SECTOR as u32 || h[28] != 1 || h[29] != 2 {
        return Err(bad("not a CCI (version 1, 2048-byte blocks, alignment 2)"));
    }
    let (size, index_offset) = (u64_at(8), u64_at(16));
    let sectors = size / SECTOR;
    if size % SECTOR != 0 || index_offset + (sectors + 1) * 4 != file.metadata()?.len() {
        return Err(bad("CCI incomplete (still being copied?)"));
    }
    Ok(sectors)
}

struct Part {
    file: File,
    first: u64,      // first sector of the image this part holds
    index: Vec<u32>, // sectors + 1 entries
}

impl Part {
    fn position(&self, sector: usize) -> u64 {
        ((self.index[sector] & 0x7FFF_FFFF) as u64) << 2
    }

    /// Decodes local sectors [from, to) into out.
    fn read(&self, from: usize, to: usize, out: &mut [u8]) -> io::Result<()> {
        let base = self.position(from);
        let mut raw = vec![0u8; (self.position(to) - base) as usize];
        self.file.read_exact_at(&mut raw, base)?;
        for (k, sector) in (from..to).enumerate() {
            let block = &raw[(self.position(sector) - base) as usize..(self.position(sector + 1) - base) as usize];
            let dst = &mut out[k * SECTOR as usize..(k + 1) * SECTOR as usize];
            if self.index[sector] & 0x8000_0000 == 0 {
                if block.len() != SECTOR as usize {
                    return Err(bad("CCI raw block is not one sector"));
                }
                dst.copy_from_slice(block);
            } else {
                let pad = *block.first().ok_or_else(|| bad("CCI empty block"))? as usize;
                if pad > 3 || block.len() < 1 + pad {
                    return Err(bad("CCI block padding"));
                }
                if lz4::decompress(&block[1..block.len() - pad], dst) != Some(SECTOR as usize) {
                    return Err(bad("CCI block does not decode to one sector"));
                }
            }
        }
        Ok(())
    }
}

pub struct Cci {
    parts: Vec<Part>,
    pub size: u64, // bytes, all parts
}

impl Cci {
    /// Opens the parts in order and loads their indexes.
    pub fn open(paths: &[PathBuf]) -> io::Result<Cci> {
        let mut parts = Vec::with_capacity(paths.len());
        let mut first = 0;
        for path in paths {
            let file = File::open(path)?;
            let sectors = part_sectors(&file)?;
            let mut h = [0u8; 8];
            file.read_exact_at(&mut h, 16)?;
            let index_offset = u64::from_le_bytes(h);
            let mut bytes = vec![0u8; ((sectors + 1) * 4) as usize];
            file.read_exact_at(&mut bytes, index_offset)?;
            let index: Vec<u32> = bytes.chunks_exact(4).map(|b| u32::from_le_bytes(b.try_into().unwrap())).collect();
            let part = Part { file, first, index };
            let ordered = (0..sectors as usize).all(|s| part.position(s) <= part.position(s + 1));
            if part.position(0) != 32 || part.position(sectors as usize) != index_offset || !ordered {
                return Err(bad("CCI index out of order"));
            }
            first += sectors;
            parts.push(part);
        }
        Ok(Cci { parts, size: first * SECTOR })
    }

    /// Reads decoded image bytes at `offset` (any alignment).
    pub fn read_at(&self, buf: &mut [u8], offset: u64) -> io::Result<()> {
        let end = offset + buf.len() as u64;
        if end > self.size {
            return Err(io::ErrorKind::UnexpectedEof.into());
        }
        let (first, last) = (offset / SECTOR, end.div_ceil(SECTOR)); // sectors [first, last)
        let mut sectors = vec![0u8; ((last - first) * SECTOR) as usize];
        for part in &self.parts {
            let part_end = part.first + part.index.len() as u64 - 1;
            let (from, to) = (first.max(part.first), last.min(part_end));
            if from >= to {
                continue;
            }
            let at = ((from - first) * SECTOR) as usize;
            part.read((from - part.first) as usize, (to - part.first) as usize, &mut sectors[at..at + ((to - from) * SECTOR) as usize])?;
        }
        let skip = (offset - first * SECTOR) as usize;
        buf.copy_from_slice(&sectors[skip..skip + buf.len()]);
        Ok(())
    }
}
