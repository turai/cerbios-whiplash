// SPDX-License-Identifier: GPL-3.0-or-later
//! LZ4 block format (no frame): a hash-chain compressor with one step of lazy
//! matching, and a bounds-checked decoder. Blocks are small here (one 2048-byte
//! CCI sector), so the whole block is the match window.

const MIN_MATCH: usize = 4;
const LAST_LITERALS: usize = 5; // the block ends with at least this many literals
const MF_LIMIT: usize = 12; // a match starts at least this far before the end
const HASH_BITS: u32 = 12;
const NONE: u16 = u16::MAX;
const MAX_ATTEMPTS: usize = 256; // chain steps per search

/// Largest input `compress` takes: every offset then fits in 16 bits.
pub const MAX_INPUT: usize = 65535;

fn read4(s: &[u8], i: usize) -> u32 {
    u32::from_le_bytes(s[i..i + 4].try_into().unwrap())
}

fn hash(v: u32) -> usize {
    (v.wrapping_mul(2654435761) >> (32 - HASH_BITS)) as usize
}

struct Chains {
    head: Vec<u16>,
    prev: Vec<u16>,
    next: usize, // first position not inserted yet
}

impl Chains {
    /// Inserts every position before `to`.
    fn insert_to(&mut self, src: &[u8], to: usize) {
        while self.next < to {
            let h = hash(read4(src, self.next));
            self.prev[self.next] = self.head[h];
            self.head[h] = self.next as u16;
            self.next += 1;
        }
    }

    /// Longest match for position `i` ending at or before `limit`: (length, offset).
    fn longest(&mut self, src: &[u8], i: usize, limit: usize) -> (usize, usize) {
        self.insert_to(src, i);
        let (mut best_len, mut best_off) = (0, 0);
        let mut cand = self.head[hash(read4(src, i))];
        let mut attempts = MAX_ATTEMPTS;
        while cand != NONE && attempts > 0 {
            let c = cand as usize;
            if src[c + best_len] == src[i + best_len] && read4(src, c) == read4(src, i) {
                let mut len = MIN_MATCH;
                while i + len < limit && src[c + len] == src[i + len] {
                    len += 1;
                }
                if len > best_len {
                    best_len = len;
                    best_off = i - c;
                    if i + len == limit {
                        break;
                    }
                }
            }
            cand = self.prev[c];
            attempts -= 1;
        }
        (best_len, best_off)
    }
}

fn put_length(out: &mut Vec<u8>, mut n: usize) {
    while n >= 255 {
        out.push(255);
        n -= 255;
    }
    out.push(n as u8);
}

fn sequence(out: &mut Vec<u8>, literals: &[u8], match_len: usize, offset: usize) {
    let lit = literals.len();
    let ml = match_len.saturating_sub(MIN_MATCH);
    let token = (lit.min(15) << 4) as u8 | if match_len > 0 { ml.min(15) as u8 } else { 0 };
    out.push(token);
    if lit >= 15 {
        put_length(out, lit - 15);
    }
    out.extend_from_slice(literals);
    if match_len > 0 {
        out.extend_from_slice(&(offset as u16).to_le_bytes());
        if ml >= 15 {
            put_length(out, ml - 15);
        }
    }
}

/// Compresses `src` (at most MAX_INPUT bytes) into one LZ4 block.
pub fn compress(src: &[u8]) -> Vec<u8> {
    assert!(src.len() <= MAX_INPUT);
    let n = src.len();
    let mut out = Vec::with_capacity(n + n / 255 + 16);
    let mut anchor = 0;
    if n > MF_LIMIT {
        let last_start = n - MF_LIMIT; // last position a match may start at
        let limit = n - LAST_LITERALS; // matches end here at the latest
        let mut ch = Chains { head: vec![NONE; 1 << HASH_BITS], prev: vec![NONE; n], next: 0 };
        let mut i = 0;
        while i <= last_start {
            let (mut len, mut off) = ch.longest(src, i, limit);
            if len < MIN_MATCH {
                i += 1;
                continue;
            }
            // Lazy: a longer match one byte on is worth a literal.
            while i < last_start {
                let (l2, o2) = ch.longest(src, i + 1, limit);
                if l2 <= len {
                    break;
                }
                i += 1;
                len = l2;
                off = o2;
            }
            sequence(&mut out, &src[anchor..i], len, off);
            i += len;
            anchor = i;
        }
    }
    sequence(&mut out, &src[anchor..], 0, 0);
    out
}

/// Decodes one LZ4 block into `dst`; returns the decoded length, or None if
/// the block is malformed or does not fit.
pub fn decompress(src: &[u8], dst: &mut [u8]) -> Option<usize> {
    let (mut ip, mut op) = (0usize, 0usize);
    let read_length = |ip: &mut usize, mut n: usize| -> Option<usize> {
        loop {
            let b = *src.get(*ip)?;
            *ip += 1;
            n += b as usize;
            if b != 255 {
                return Some(n);
            }
        }
    };
    loop {
        let token = *src.get(ip)?;
        ip += 1;
        let mut lit = (token >> 4) as usize;
        if lit == 15 {
            lit = read_length(&mut ip, lit)?;
        }
        if ip + lit > src.len() || op + lit > dst.len() {
            return None;
        }
        dst[op..op + lit].copy_from_slice(&src[ip..ip + lit]);
        ip += lit;
        op += lit;
        if ip == src.len() {
            return Some(op); // the last sequence has literals only
        }
        let offset = u16::from_le_bytes([*src.get(ip)?, *src.get(ip + 1)?]) as usize;
        ip += 2;
        if offset == 0 || offset > op {
            return None;
        }
        let mut len = (token & 15) as usize;
        if len == 15 {
            len = read_length(&mut ip, len)?;
        }
        len += MIN_MATCH;
        if op + len > dst.len() {
            return None;
        }
        for k in 0..len {
            dst[op + k] = dst[op + k - offset]; // byte by byte: the copy may overlap
        }
        op += len;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn round_trip(data: &[u8]) {
        let c = compress(data);
        let mut d = vec![0u8; data.len()];
        assert_eq!(decompress(&c, &mut d), Some(data.len()));
        assert_eq!(&d[..], data);
    }

    #[test]
    fn shapes() {
        round_trip(&[]);
        round_trip(&[7]);
        round_trip(&[0; 12]);
        round_trip(&[0; 13]);
        round_trip(&[0; 2048]);
        round_trip(&[0xFF; 65535]);
        let mut x = 12345u32;
        let noise: Vec<u8> = (0..2048).map(|_| { x = x.wrapping_mul(1103515245).wrapping_add(12345); (x >> 16) as u8 }).collect();
        round_trip(&noise);
        let text: Vec<u8> = b"the quick brown fox jumps over the lazy dog. ".iter().cycle().take(2048).copied().collect();
        round_trip(&text);
        let mixed: Vec<u8> = noise.iter().enumerate().map(|(i, &b)| if i % 64 < 40 { (i % 7) as u8 } else { b }).collect();
        round_trip(&mixed);
    }

    #[test]
    fn rejects_bad_offset() {
        let mut d = [0u8; 16];
        assert_eq!(decompress(&[0x10, b'a', 5, 0], &mut d), None);
    }
}
