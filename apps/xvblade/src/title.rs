// SPDX-License-Identifier: GPL-3.0-or-later
//! The game in an image: the title name and id from its default.xbe.
//!
//! The Xbox file system (XDVDFS) has its volume descriptor in sector 32
//! (offset 0x10000) of the game data: "MICROSOFT*XBOX*MEDIA", then the root
//! directory's sector (u32 at 0x14) and size (u32 at 0x18). The game data
//! starts at offset 0 in an XISO (and in a CCI, once decoded); a redump image
//! has the video partition first, and the game data at an offset that depends
//! on the disc generation.
//!
//! A directory is a binary tree of entries: u16 left and u16 right (offsets
//! in 4-byte units from the directory's start, 0 = none; 0xFFFF fills the
//! rest of a sector), u32 sector, u32 size, u8 attributes, u8 name length,
//! the name. default.xbe's certificate (address at 0x118, relative to the
//! base address at 0x104) holds the title id (u32 at +8) and name (40 UTF-16
//! characters at +0xC).

use std::io;

const SECTOR: u64 = 2048;
const MAGIC: &[u8] = b"MICROSOFT*XBOX*MEDIA";
/// Where the game data may start: XISO/CCI, then redump XGD1, XGD2, XGD3.
const GAME_DATA: [u64; 4] = [0, 0x1830_0000, 0x0FD9_0000, 0x0208_0000];
const MAX_DIRECTORY: u32 = 1 << 20;
const MAX_ENTRIES: usize = 4096;

/// What a client is told about an image besides its file name.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Title {
    pub id: u32,
    pub name: String,
}

/// Reads `buf.len()` bytes at `offset` of the image.
pub trait ReadAt {
    fn read_at(&self, buf: &mut [u8], offset: u64) -> io::Result<()>;
}

fn le16(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}

fn le32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(b[o..o + 4].try_into().unwrap())
}

fn read(image: &dyn ReadAt, size: u64, offset: u64, length: usize) -> Option<Vec<u8>> {
    if offset.checked_add(length as u64)? > size {
        return None;
    }
    let mut buf = vec![0u8; length];
    image.read_at(&mut buf, offset).ok()?;
    Some(buf)
}

/// The sector and size of the file `wanted` in a directory (case-insensitive).
fn find(directory: &[u8], wanted: &str) -> Option<(u32, u32)> {
    let mut pending = vec![0usize];
    let mut visited = 0;
    while let Some(at) = pending.pop() {
        visited += 1;
        if visited > MAX_ENTRIES || at + 14 > directory.len() {
            continue;
        }
        let (left, right) = (le16(directory, at), le16(directory, at + 2));
        if left == 0xFFFF {
            continue; // sector padding
        }
        let length = directory[at + 13] as usize;
        let name = directory.get(at + 14..at + 14 + length)?;
        if name.eq_ignore_ascii_case(wanted.as_bytes()) {
            return Some((le32(directory, at + 4), le32(directory, at + 8)));
        }
        for next in [left, right] {
            if next != 0 {
                pending.push(next as usize * 4);
            }
        }
    }
    None
}

fn title_at(image: &dyn ReadAt, size: u64, base: u64) -> Option<Title> {
    let volume = read(image, size, base + 32 * SECTOR, 0x1C)?;
    if &volume[..MAGIC.len()] != MAGIC {
        return None;
    }
    let (root, root_size) = (le32(&volume, 0x14), le32(&volume, 0x18));
    if root_size == 0 || root_size > MAX_DIRECTORY {
        return None;
    }
    let directory = read(image, size, base + root as u64 * SECTOR, root_size as usize)?;
    let (sector, length) = find(&directory, "default.xbe")?;
    let xbe = base + sector as u64 * SECTOR;
    let header = read(image, size, xbe, 0x11C)?;
    if &header[..4] != b"XBEH" {
        return None;
    }
    let certificate = le32(&header, 0x118).checked_sub(le32(&header, 0x104))?;
    if certificate as u64 + 0x5C > length as u64 {
        return None;
    }
    let cert = read(image, size, xbe + certificate as u64, 0x5C)?;
    let units: Vec<u16> = (0..40).map(|k| le16(&cert, 0xC + k * 2)).take_while(|&c| c != 0).collect();
    let name = String::from_utf16_lossy(&units).trim().to_string();
    (!name.is_empty()).then(|| Title { id: le32(&cert, 8), name })
}

/// The image's title, if it holds an Xbox game whose default.xbe is readable.
pub fn read_title(image: &dyn ReadAt, size: u64) -> Option<Title> {
    GAME_DATA.iter().find_map(|&base| title_at(image, size, base))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// `data` placed at `base`, zeros before it.
    struct Bytes {
        base: u64,
        data: Vec<u8>,
    }
    impl Bytes {
        fn size(&self) -> u64 {
            self.base + self.data.len() as u64
        }
    }
    impl ReadAt for Bytes {
        fn read_at(&self, buf: &mut [u8], offset: u64) -> io::Result<()> {
            for (k, b) in buf.iter_mut().enumerate() {
                let at = offset + k as u64;
                *b = if at < self.base { 0 } else { self.data[(at - self.base) as usize] };
            }
            Ok(())
        }
    }

    fn entry(left: u16, right: u16, sector: u32, size: u32, name: &str) -> Vec<u8> {
        let mut e = vec![];
        e.extend(left.to_le_bytes());
        e.extend(right.to_le_bytes());
        e.extend(sector.to_le_bytes());
        e.extend(size.to_le_bytes());
        e.push(0x20);
        e.push(name.len() as u8);
        e.extend(name.as_bytes());
        while e.len() % 4 != 0 {
            e.push(0xFF);
        }
        e
    }

    /// An XISO with "media" at the root and default.xbe as its right child.
    fn image() -> Vec<u8> {
        let base = 0;
        let mut img = vec![0u8; 40 * SECTOR as usize];
        let vd = base + 32 * SECTOR as usize;
        img[vd..vd + MAGIC.len()].copy_from_slice(MAGIC);
        img[vd + 0x14..vd + 0x18].copy_from_slice(&33u32.to_le_bytes());
        let mut dir = entry(0, 0, 0, 0, "media");
        let right = (dir.len() / 4) as u16;
        dir[2..4].copy_from_slice(&right.to_le_bytes());
        dir.extend(entry(0, 0, 34, 0x2000, "DEFAULT.XBE"));
        img[vd + 0x18..vd + 0x1C].copy_from_slice(&(dir.len() as u32).to_le_bytes());
        let d = base + 33 * SECTOR as usize;
        img[d..d + dir.len()].copy_from_slice(&dir);
        let x = base + 34 * SECTOR as usize;
        img[x..x + 4].copy_from_slice(b"XBEH");
        img[x + 0x104..x + 0x108].copy_from_slice(&0x10000u32.to_le_bytes());
        img[x + 0x118..x + 0x11C].copy_from_slice(&0x10400u32.to_le_bytes());
        let c = x + 0x400;
        img[c + 8..c + 12].copy_from_slice(&0x4541_0389u32.to_le_bytes());
        for (k, u) in "Batman Begins".encode_utf16().enumerate() {
            img[c + 0xC + k * 2..c + 0xE + k * 2].copy_from_slice(&u.to_le_bytes());
        }
        img
    }

    #[test]
    fn xiso() {
        let img = Bytes { base: 0, data: image() };
        let t = read_title(&img, img.size()).unwrap();
        assert_eq!(t, Title { id: 0x4541_0389, name: "Batman Begins".into() });
    }

    #[test]
    fn redump_game_partition() {
        let img = Bytes { base: 0x1830_0000, data: image() };
        assert_eq!(read_title(&img, img.size()).unwrap().id, 0x4541_0389);
    }

    #[test]
    fn not_a_game() {
        let img = Bytes { base: 0, data: vec![0u8; 0x20000] };
        assert_eq!(read_title(&img, img.size()), None);
        // entries pointing back at each other end at the visit limit
        let mut data = image();
        let d = 33 * SECTOR as usize;
        data[d..d + 2].copy_from_slice(&5u16.to_le_bytes()); // root's left -> default.xbe's entry
        let e = d + 20;
        data[e..e + 2].copy_from_slice(&0u16.to_le_bytes());
        data[e + 2..e + 4].copy_from_slice(&5u16.to_le_bytes()); // which points at itself
        data[e + 14..e + 25].copy_from_slice(b"NOTIT.XBE\0\0");
        let img = Bytes { base: 0, data };
        assert_eq!(read_title(&img, img.size()), None);
    }
}
