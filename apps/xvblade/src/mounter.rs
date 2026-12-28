// SPDX-License-Identifier: GPL-3.0-or-later
//! The default.xbe that starts an image from the hard disk ("xvbx -m"): the
//! program in mounter/mounter.c, with the game's own certificate (title, id,
//! region), title image and logo, so a dashboard shows it as the game.

/// Code for address 0x11000: the addresses of its entry point and imports first.
const PROGRAM: &[u8] = include_bytes!("mounter.bin");
const BASE: u32 = 0x10000;
const PAGE: usize = 0x1000;
const HEADER: usize = 0x178;
const SECTION: usize = 56;
const TITLE_IMAGE: &str = "$$XTIMAGE";
// The entry point and import table are XORed with these in a retail XBE.
const ENTRY_KEY: u32 = 0xA8FC_57AB;
const IMPORT_KEY: u32 = 0x5B6D_40B6;

fn le32(d: &[u8], at: usize) -> Option<u32> {
    d.get(at..at + 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()))
}

fn put(d: &mut [u8], at: usize, v: u32) {
    d[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

/// What the mounter takes from the game's default.xbe.
pub struct Game {
    certificate: Vec<u8>,
    logo: Vec<u8>,
    pub title_image: Option<Vec<u8>>, // XPR, as in UDATA's TitleImage.xbx
}

/// `read(offset, length)` reads the game's default.xbe.
pub fn game(read: &dyn Fn(u64, usize) -> Option<Vec<u8>>) -> Option<Game> {
    let start = read(0, HEADER)?;
    if &start[..4] != b"XBEH" {
        return None;
    }
    let base = le32(&start, 0x104)?;
    let headers = read(0, (le32(&start, 0x108)? as usize).min(1 << 20))?;
    let at = |field: usize| Some(le32(&headers, field)?.checked_sub(base)? as usize);
    let place = at(0x118)?;
    let length = (le32(&headers, place)? as usize).clamp(0x1D0, 0x400);
    let certificate = match headers.get(place..place + length) {
        Some(c) => c.to_vec(),
        None => headers.get(place..place + 0x1D0)?.to_vec(),
    };
    let logo = at(0x170).and_then(|a| headers.get(a..a + le32(&headers, 0x174)? as usize)).unwrap_or_default().to_vec();
    let sections = at(0x120)?;
    let title_image = (0..le32(&headers, 0x11C)?.min(256) as usize).find_map(|k| {
        let s = sections + k * SECTION;
        let name = le32(&headers, s + 20)?.checked_sub(base)? as usize;
        if !headers.get(name..)?.starts_with(format!("{TITLE_IMAGE}\0").as_bytes()) {
            return None;
        }
        let mut data = read(le32(&headers, s + 12)? as u64, (le32(&headers, s + 16)? as usize).min(1 << 20))?;
        if !data.starts_with(b"XPR0") {
            return None;
        }
        data.truncate(le32(&data, 4)? as usize); // the image's own size
        Some(data)
    });
    Some(Game { certificate, logo, title_image })
}

/// Whether an XBE is a mounter made here.
pub fn is_mounter(xbe: &[u8]) -> bool {
    xbe.starts_with(b"XBEH") && xbe.get(PAGE..PAGE + 8) == Some(&PROGRAM[..8])
        && xbe.windows(24).any(|w| w == b"\\Device\\Virtual0\\Image0\0")
}

/// The mounter for a game.
pub fn make(game: &Game) -> Vec<u8> {
    let mut sections: Vec<(&str, u32, &[u8])> = vec![(".text", 0x36, PROGRAM)]; // loaded, executable, read-only
    if let Some(image) = &game.title_image {
        sections.push((TITLE_IMAGE, 0x38, image)); // an inserted file
    }
    // The headers: header, certificate, section headers, the counters of the
    // pages they share, TLS (none), names, logo.
    let certificate = HEADER;
    let table = certificate + game.certificate.len().next_multiple_of(4);
    let counters = table + sections.len() * SECTION;
    let tls = (counters + (sections.len() + 1) * 2).next_multiple_of(4);
    let mut name = tls + 28; // its 24 bytes and the index
    let logo = (name + sections.iter().map(|s| s.0.len() + 1).sum::<usize>()).next_multiple_of(4);
    // A logo that would not leave the headers in one page stays out.
    let logo_data: &[u8] = if logo + game.logo.len() <= PAGE { &game.logo } else { &[] };
    let end = logo + logo_data.len();
    assert!(end <= PAGE);

    let va = |at: usize| BASE + at as u32;
    let mut x = vec![0u8; PAGE];
    x[..4].copy_from_slice(b"XBEH");
    x[certificate..certificate + game.certificate.len()].copy_from_slice(&game.certificate);
    put(&mut x, certificate, game.certificate.len() as u32);
    // It starts from the hard disk, and is another version than the game, or
    // the console would give it the game's title update.
    let media = le32(&x, certificate + 0x9C).unwrap_or(0);
    put(&mut x, certificate + 0x9C, media | 0x4000_01FF);
    x[certificate + 0xAF] |= 0x80;
    put(&mut x, tls + 8, va(tls + 24));
    x[logo..end].copy_from_slice(logo_data);

    for (k, (title, flags, data)) in sections.iter().enumerate() {
        let (at, header) = (x.len(), table + k * SECTION);
        x.extend_from_slice(data);
        x.resize(x.len().next_multiple_of(PAGE), 0);
        x[name..name + title.len()].copy_from_slice(title.as_bytes());
        // Each page in the file goes to the same place in memory.
        let fields = [*flags, va(at), data.len() as u32, at as u32, data.len() as u32, va(name), 0, va(counters + k * 2), va(counters + k * 2 + 2)];
        for (i, v) in fields.iter().enumerate() {
            put(&mut x, header + i * 4, *v);
        }
        let mut digested = (data.len() as u32).to_le_bytes().to_vec();
        digested.extend_from_slice(data);
        x[header + 36..header + 56].copy_from_slice(&sha1(&digested));
        name += title.len() + 1;
    }

    let size = x.len() as u32;
    let program = |at: usize| le32(PROGRAM, at).unwrap();
    for (at, v) in [
        (0x104, BASE),
        (0x108, end as u32),
        (0x10C, size),
        (0x110, HEADER as u32),
        (0x118, va(certificate)),
        (0x11C, sections.len() as u32),
        (0x120, va(table)),
        (0x124, 4), // limit to 64 MB, as a retail title
        (0x128, program(0) ^ ENTRY_KEY),
        (0x12C, va(tls)),
        (0x130, 0x10000), // stack
        (0x13C, BASE),
        (0x140, size),
        (0x158, program(4) ^ IMPORT_KEY),
        (0x170, if logo_data.is_empty() { 0 } else { va(logo) }),
        (0x174, logo_data.len() as u32),
    ] {
        put(&mut x, at, v);
    }
    x
}

/// SHA-1 (FIPS 180-4), of a section with its length before it: what the kernel
/// checks a section by.
fn sha1(data: &[u8]) -> [u8; 20] {
    let mut h = [0x67452301u32, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0];
    let mut padded = data.to_vec();
    padded.push(0x80);
    padded.resize((padded.len() + 8).next_multiple_of(64) - 8, 0);
    padded.extend_from_slice(&(data.len() as u64 * 8).to_be_bytes());
    for block in padded.chunks_exact(64) {
        let mut w = [0u32; 80];
        for (w, b) in w.iter_mut().zip(block.chunks_exact(4)) {
            *w = u32::from_be_bytes(b.try_into().unwrap());
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let [mut a, mut b, mut c, mut d, mut e] = h;
        for (i, w) in w.iter().enumerate() {
            let (f, k) = match i / 20 {
                0 => (b & c | !b & d, 0x5A827999),
                1 => (b ^ c ^ d, 0x6ED9EBA1),
                2 => (b & c | b & d | c & d, 0x8F1BBCDC),
                _ => (b ^ c ^ d, 0xCA62C1D6u32),
            };
            let t = a.rotate_left(5).wrapping_add(f).wrapping_add(e).wrapping_add(k).wrapping_add(*w);
            (e, d, c, b, a) = (d, c, b.rotate_left(30), a, t);
        }
        for (h, v) in h.iter_mut().zip([a, b, c, d, e]) {
            *h = h.wrapping_add(v);
        }
    }
    let mut out = [0u8; 20];
    out.chunks_exact_mut(4).zip(h).for_each(|(o, h)| o.copy_from_slice(&h.to_be_bytes()));
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sha1_known() {
        let hex = |d: &[u8]| sha1(d).iter().map(|b| format!("{b:02x}")).collect::<String>();
        assert_eq!(hex(b"abc"), "a9993e364706816aba3e25717850c26c9cd0d89d");
        assert_eq!(hex(&[b'a'; 1000]), "291e9a6c66994949b57ba5e650361e98fc36b1ba");
    }

    /// A mounter read back as if it were a game gives the same parts again.
    #[test]
    fn a_mounter_holds_the_games_certificate_and_image() {
        let mut certificate = vec![0u8; 0x1D0];
        certificate[..4].copy_from_slice(&0x1D0u32.to_le_bytes());
        certificate[8..12].copy_from_slice(&0x4541_005Au32.to_le_bytes());
        let mut image = b"XPR0\x00\x28\x00\x00".to_vec();
        image.resize(0x2800, 7);
        for title_image in [Some(image), None] {
            let game1 = Game { certificate: certificate.clone(), logo: vec![5; 0x2B2], title_image };
            let xbe = make(&game1);
            assert!(is_mounter(&xbe));
            let game2 = game(&|at, n| xbe.get(at as usize..at as usize + n).map(|d| d.to_vec())).unwrap();
            assert_eq!(game2.title_image, game1.title_image);
            assert_eq!(game2.logo, game1.logo);
            assert_eq!(le32(&game2.certificate, 8), Some(0x4541_005A));
            assert_eq!(le32(&game2.certificate, 0xAC), Some(0x8000_0000));
        }
    }
}
