// SPDX-License-Identifier: GPL-3.0-or-later
//! Writing CCI images (Team-Resurgent libCCI FORMAT.md) for xvbx. Sectors
//! come from a reader callback, are LZ4-compressed on all threads, decoded
//! again and compared, and written in order by one writer.

use crate::lz4;
use std::collections::BTreeMap;
use std::fs::{self, File};
use std::io::{BufWriter, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{mpsc, Condvar, Mutex};
use std::time::Instant;

pub const SECTOR: usize = 2048;
const COMPRESSED_BELOW: usize = SECTOR - 8; // libCCI stores a sector compressed below this
const SPLIT_LIMIT: u64 = 0xFFFF_FFFF; // largest FATX file
const BATCH: u64 = 512; // sectors per work item

/// Compressed blocks of a run of sectors, as they go into the file.
struct Batch {
    data: Vec<u8>,
    blocks: Vec<(u32, bool)>, // (length, LZ4) per sector
}

fn encode(sector: &[u8], out: &mut Vec<u8>) -> Result<bool, String> {
    let c = lz4::compress(sector);
    if c.is_empty() || c.len() >= COMPRESSED_BELOW {
        out.extend_from_slice(sector);
        return Ok(false);
    }
    let mut check = [0u8; SECTOR];
    if lz4::decompress(&c, &mut check) != Some(SECTOR) || check[..] != *sector {
        return Err("LZ4 self-check failed: compressed sector does not decode back".into());
    }
    let pad = (4 - (c.len() + 1) % 4) % 4;
    out.push(pad as u8);
    out.extend_from_slice(&c);
    out.extend(std::iter::repeat(0).take(pad));
    Ok(true)
}

struct Part {
    tmp: PathBuf,
    out: BufWriter<File>,
    pos: u64,
    index: Vec<u32>,
}

impl Part {
    fn create(tmp: PathBuf) -> Result<Part, String> {
        let f = File::create(&tmp).map_err(|e| format!("{}: {e}", tmp.display()))?;
        let mut out = BufWriter::with_capacity(1 << 20, f);
        out.write_all(&[0u8; 32]).map_err(|e| e.to_string())?;
        Ok(Part { tmp, out, pos: 32, index: Vec::new() })
    }

    fn add(&mut self, block: &[u8], lz4: bool) -> Result<(), String> {
        if self.pos >> 2 > 0x7FFF_FFFF {
            return Err("part too large for a CCI index (8 GiB); split it with -s".into());
        }
        self.index.push((self.pos >> 2) as u32 | if lz4 { 0x8000_0000 } else { 0 });
        self.out.write_all(block).map_err(|e| e.to_string())?;
        self.pos += block.len() as u64;
        Ok(())
    }

    /// Size of the file once this block and the index are written.
    fn size_with(&self, block_len: usize) -> u64 {
        self.pos + block_len as u64 + (self.index.len() as u64 + 2) * 4
    }

    fn finish(mut self) -> Result<PathBuf, String> {
        let io = |e: std::io::Error| e.to_string();
        let sectors = self.index.len() as u64;
        self.index.push((self.pos >> 2) as u32);
        for e in &self.index {
            self.out.write_all(&e.to_le_bytes()).map_err(io)?;
        }
        let mut h = Vec::with_capacity(32);
        h.extend_from_slice(b"CCIM");
        h.extend_from_slice(&32u32.to_le_bytes());
        h.extend_from_slice(&(sectors * SECTOR as u64).to_le_bytes());
        h.extend_from_slice(&self.pos.to_le_bytes()); // index offset
        h.extend_from_slice(&(SECTOR as u32).to_le_bytes());
        h.extend_from_slice(&[1, 2, 0, 0]); // version, index alignment, reserved
        self.out.seek(SeekFrom::Start(0)).map_err(io)?;
        self.out.write_all(&h).map_err(io)?;
        self.out.flush().map_err(io)?;
        Ok(self.tmp)
    }
}

/// Writes sectors [0, total) to `out` (or out-stem.N.cci parts with `split`).
/// `read(first, buf)` fills buf with sectors starting at `first`; it is called
/// from all threads at once. Sectors where `used` is false are zeroed.
/// Prints progress to stderr; returns the files written, with their names.
pub fn write(
    read: &(dyn Fn(u64, &mut [u8]) -> Result<(), String> + Sync),
    used: Option<&[bool]>,
    total: u64,
    out: &Path,
    split: bool,
    threads: usize,
) -> Result<Vec<PathBuf>, String> {
    let stem = out.with_extension(""); // name.cci -> name; parts are name.N.cci
    let batches = total.div_ceil(BATCH);
    let next = AtomicU64::new(0);
    let written = (Mutex::new(0u64), Condvar::new()); // batches written so far
    let stop = AtomicBool::new(false);
    let window = 4 * threads as u64; // batches in flight ahead of the writer
    let (tx, rx) = mpsc::channel::<(u64, Result<Batch, String>)>();

    let result = std::thread::scope(|s| {
        for _ in 0..threads {
            let tx = tx.clone();
            let (next, written, stop) = (&next, &written, &stop);
            s.spawn(move || loop {
                let b = next.fetch_add(1, Ordering::Relaxed);
                if b >= batches || stop.load(Ordering::Relaxed) {
                    return;
                }
                {
                    let mut w = written.0.lock().unwrap();
                    while b >= *w + window && !stop.load(Ordering::Relaxed) {
                        w = written.1.wait(w).unwrap();
                    }
                }
                let first = b * BATCH;
                let count = BATCH.min(total - first) as usize;
                let work = || -> Result<Batch, String> {
                    let mut buf = vec![0u8; count * SECTOR];
                    read(first, &mut buf)?;
                    let mut batch = Batch { data: Vec::with_capacity(buf.len() / 2), blocks: Vec::with_capacity(count) };
                    for (k, sector) in buf.chunks_mut(SECTOR).enumerate() {
                        if used.is_some_and(|u| !u[first as usize + k]) {
                            sector.fill(0);
                        }
                        let start = batch.data.len();
                        let lz4 = encode(sector, &mut batch.data).map_err(|e| format!("sector {}: {e}", first as usize + k))?;
                        batch.blocks.push(((batch.data.len() - start) as u32, lz4));
                    }
                    Ok(batch)
                };
                if tx.send((b, work())).is_err() {
                    return;
                }
            });
        }
        drop(tx);

        // Writer: takes batches in order and cuts parts at the split limit.
        let mut parts: Vec<PathBuf> = Vec::new();
        let tmp = |n: usize| PathBuf::from(format!("{}.{n}.cci.tmp", stem.display()));
        let mut run = || -> Result<(), String> {
            let mut part = Part::create(tmp(1))?;
            let mut pending = BTreeMap::new();
            let (mut done, mut bytes_out) = (0u64, 0u64);
            let (t0, mut shown) = (Instant::now(), Instant::now());
            while done < batches {
                let (b, batch) = rx.recv().map_err(|_| "a worker stopped".to_string())?;
                pending.insert(b, batch?);
                while let Some(batch) = pending.remove(&done) {
                    let mut at = 0;
                    for &(len, lz4) in &batch.blocks {
                        let block = &batch.data[at..at + len as usize];
                        at += len as usize;
                        if split && !part.index.is_empty() && part.size_with(block.len()) > SPLIT_LIMIT {
                            let next = Part::create(tmp(parts.len() + 2))?;
                            parts.push(std::mem::replace(&mut part, next).finish()?);
                        }
                        part.add(block, lz4)?;
                    }
                    bytes_out += batch.data.len() as u64;
                    done += 1;
                    *written.0.lock().unwrap() = done;
                    written.1.notify_all();
                }
                if shown.elapsed().as_secs() >= 1 {
                    shown = Instant::now();
                    let bytes_in = (done * BATCH).min(total) * SECTOR as u64;
                    eprint!(
                        "\r{:3}%  {} MiB -> {} MiB  {:.0} MiB/s ",
                        bytes_in * 100 / (total * SECTOR as u64).max(1),
                        bytes_in >> 20,
                        bytes_out >> 20,
                        (bytes_in >> 20) as f64 / t0.elapsed().as_secs_f64()
                    );
                }
            }
            parts.push(part.finish()?);
            Ok(())
        };
        let r = run();
        if r.is_err() {
            {
                let _w = written.0.lock().unwrap(); // under the lock: no worker misses the wakeup
                stop.store(true, Ordering::Relaxed);
            }
            written.1.notify_all();
            while rx.recv().is_ok() {} // let the workers finish
        }
        r.map(|_| parts)
    });
    eprintln!();

    let parts = match result {
        Ok(p) => p,
        Err(e) => {
            let tmps = (1..).map(|n| PathBuf::from(format!("{}.{n}.cci.tmp", stem.display())));
            for t in tmps.take_while(|t| t.exists()) {
                let _ = fs::remove_file(t);
            }
            return Err(e);
        }
    };
    let names: Vec<PathBuf> = if parts.len() == 1 {
        vec![out.to_path_buf()]
    } else {
        (1..=parts.len()).map(|n| PathBuf::from(format!("{}.{n}.cci", stem.display()))).collect()
    };
    for (tmp, name) in parts.iter().zip(&names) {
        fs::rename(tmp, name).map_err(|e| format!("{}: {e}", name.display()))?;
    }
    Ok(names)
}
