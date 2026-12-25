//! What comes from the console: plugins/xdi/protocol.h, taken apart.

pub const PORT: u16 = 28843;
pub const PAIRS_PER_SECOND: u32 = 48000;
const VERSION: u32 = 1;

/// The datagram that asks a console to stream here; once a second.
pub fn hello() -> [u8; 8] {
    let mut packet = *b"XDI?\0\0\0\0";
    packet[4..].copy_from_slice(&VERSION.to_le_bytes());
    packet
}

fn u16_at(data: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([data[at], data[at + 1]])
}
fn u32_at(data: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([data[at], data[at + 1], data[at + 2], data[at + 3]])
}

#[derive(Clone, Debug, PartialEq)]
pub struct Status {
    pub state: u8,
    pub gpu_scaled: bool,
    pub fps: u32,
    pub source: (u32, u32),
    pub encode_us: u32,
    pub free_kb: u32,
}

impl Status {
    /// Why there is no picture, if there is none.
    pub fn problem(&self) -> Option<&'static str> {
        match self.state {
            0 => Some("waiting for the game's first frame (needs EnableScreenshots or InAppLCDEnable in cerbios.ini)"),
            1 => None,
            2 => Some("this game's frame buffers were not found"),
            3 => Some("not enough free memory on the console"),
            4 => Some("not a Cerbios version xdi.dll knows"),
            _ => Some("unknown state"),
        }
    }
}

pub struct Video<'a> {
    pub width: u32,
    pub height: u32,
    pub last: bool,
    first: usize,
    runs: &'a [u8],
}

pub enum Packet<'a> {
    Status(Status),
    Video(Video<'a>),
    /// The first pair's number, then 16-bit stereo samples.
    Sound(u32, &'a [u8]),
}

pub fn parse(data: &[u8]) -> Option<Packet<'_>> {
    match data.get(..4)? {
        b"XDI!" if data.len() >= 28 => Some(Packet::Status(Status {
            state: data[5],
            gpu_scaled: data[6] != 0,
            fps: data[7] as u32,
            source: (u16_at(data, 8) as u32, u16_at(data, 10) as u32),
            encode_us: u32_at(data, 16),
            free_kb: u32_at(data, 24),
        })),
        b"XDIV" if data.len() >= 20 => {
            let (width, height) = (u16_at(data, 12) as u32, u16_at(data, 14) as u32);
            if width == 0 || height == 0 || (width | height) & 3 != 0 || width > 2048 || height > 2048 {
                return None;
            }
            Some(Packet::Video(Video {
                width,
                height,
                first: u16_at(data, 16) as usize,
                last: u16_at(data, 18) != 0,
                runs: &data[20..],
            }))
        }
        b"XDIS" if data.len() >= 8 => Some(Packet::Sound(u32_at(data, 4), &data[8..data.len() & !3])),
        _ => None,
    }
}

/// The console's picture as it is known so far.
#[derive(Clone, Default)]
pub struct Picture {
    pub width: u32,
    pub height: u32,
    pub rgba: Vec<u8>,
    seen: Vec<bool>,
    missing: usize,
}

fn colour(c: u16) -> [u32; 3] {
    let (r, g, b) = ((c >> 11) as u32, (c >> 5 & 63) as u32, (c & 31) as u32);
    [r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2]
}

impl Picture {
    /// Every block has come at least once.
    pub fn complete(&self) -> bool {
        self.width != 0 && self.missing == 0
    }

    fn put(&mut self, block: usize, colours: &[[u32; 3]; 4], indices: u32) {
        let across = self.width as usize / 4;
        let (left, top) = (block % across * 4, block / across * 4);
        for y in 0..4 {
            let line = ((top + y) * self.width as usize + left) * 4;
            for x in 0..4 {
                let c = colours[(indices >> (2 * (y * 4 + x)) & 3) as usize];
                self.rgba[line + x * 4..line + x * 4 + 4].copy_from_slice(&[c[0] as u8, c[1] as u8, c[2] as u8, 255]);
            }
        }
        if !self.seen[block] {
            self.seen[block] = true;
            self.missing -= 1;
        }
    }

    /// Takes a packet in. A damaged one is used as far as it makes sense.
    pub fn apply(&mut self, video: &Video) {
        if (self.width, self.height) != (video.width, video.height) {
            let (width, height) = (video.width, video.height);
            let blocks = (width / 4 * (height / 4)) as usize;
            *self = Picture { width, height, rgba: vec![0; blocks * 64], seen: vec![false; blocks], missing: blocks };
        }
        let (blocks, mut at, mut data) = (self.seen.len(), video.first, video.runs);
        while let Some((&run, rest)) = data.split_first() {
            data = rest;
            let count = (run & 0x3F) as usize + 1;
            if at + count > blocks {
                return;
            }
            match run >> 6 {
                0 => {}
                2 => {
                    if data.len() < count * 8 {
                        return;
                    }
                    for i in 0..count {
                        let b = &data[i * 8..];
                        let (c0, c1) = (colour(u16_at(b, 0)), colour(u16_at(b, 2)));
                        let mix = |a: [u32; 3], b: [u32; 3]| [0, 1, 2].map(|k| (2 * a[k] + b[k]) / 3);
                        self.put(at + i, &[c0, c1, mix(c0, c1), mix(c1, c0)], u32_at(b, 4));
                    }
                    data = &data[count * 8..];
                }
                kind => {
                    let colours = if kind == 1 { count } else { 1 };
                    if data.len() < colours * 2 {
                        return;
                    }
                    for i in 0..count {
                        self.put(at + i, &[colour(u16_at(data, if kind == 1 { i * 2 } else { 0 })); 4], 0);
                    }
                    data = &data[colours * 2..];
                }
            }
            at += count;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(first: u16, runs: &[u8]) -> Vec<u8> {
        let mut p = b"XDIV".to_vec();
        p.extend([7, 0, 0, 0, 0, 0, 0, 0, 8, 0, 8, 0]); // frame 7, 8x8: four blocks
        p.extend(first.to_le_bytes());
        p.extend([1, 0]);
        p.extend(runs);
        p
    }
    fn apply(picture: &mut Picture, data: &[u8]) {
        match parse(data) {
            Some(Packet::Video(v)) => picture.apply(&v),
            _ => panic!("not a video packet"),
        }
    }
    fn pixel(p: &Picture, x: usize, y: usize) -> [u8; 3] {
        let at = (y * p.width as usize + x) * 4;
        [p.rgba[at], p.rgba[at + 1], p.rgba[at + 2]]
    }

    #[test]
    fn runs_of_every_kind() {
        let mut p = Picture::default();
        // Block 0 red, 1 green; 2 left out; 3 white and black with the two between.
        apply(&mut p, &packet(0, &[0x41, 0x00, 0xF8, 0xE0, 0x07, 0x00, 0x80, 0xFF, 0xFF, 0, 0, 0b11100100, 0, 0, 0]));
        assert_eq!(pixel(&p, 0, 0), [255, 0, 0]);
        assert_eq!(pixel(&p, 7, 3), [0, 255, 0]);
        assert_eq!([4, 5, 6, 7].map(|x| pixel(&p, x, 4)[0]), [255, 0, 170, 85]);
        assert!(!p.complete());
        // One colour for the last two blocks.
        apply(&mut p, &packet(2, &[0xC1, 0x1F, 0x00]));
        assert_eq!((pixel(&p, 0, 4), pixel(&p, 7, 7)), ([0, 0, 255], [0, 0, 255]));
        assert_eq!(pixel(&p, 0, 0), [255, 0, 0]);
        assert!(p.complete());
    }

    #[test]
    fn damaged_packets_do_no_harm() {
        let mut p = Picture::default();
        let whole = packet(0, &[0x83, 1, 2, 3, 4, 5, 6, 7, 8, 1, 2, 3, 4, 5, 6, 7, 8, 9]);
        for n in 0..whole.len() {
            if let Some(Packet::Video(v)) = parse(&whole[..n]) {
                p.apply(&v);
            }
        }
        for (first, run) in [(0, 0xFF), (3, 0x41), (4, 0x40), (0xFFFF, 0x80)] {
            apply(&mut p, &packet(first, &[run, 1, 2, 3, 4]));
        }
        let mut odd = packet(0, &[]);
        odd[12] = 7; // not a multiple of 4
        assert!(parse(&odd).is_none());
    }
}
