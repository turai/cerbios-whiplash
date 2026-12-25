// SPDX-License-Identifier: GPL-3.0-or-later
//! xvbx: extracts and rebuilds Xbox disc images, on all cores.
//!   xvbx x [-j n] <image> [dir]          extract the files
//!   xvbx c [-j n] [-s] <dir> [out]       build an image from a directory
//!   xvbx r [-j n] [-s] [-a] <image> [out] rebuild: repack the files tightly
//!                                        (-a: keep every sector, layout as is)
//!
//! <image> is an XISO, a redump image (game partition) or a CCI (name.cci, or
//! name.1.cci of a split set). [out] ending in .cci is written as CCI (LZ4,
//! every sector checked, -s splits it for FATX), anything else as XISO. A
//! rebuild keeps only the files: padding, video partition and unused sectors
//! go. Copies between plain files use copy_file_range (block cloning on ZFS,
//! btrfs, XFS); files are cut into 8 MiB pieces so one big file uses all cores.

#[path = "../lz4.rs"]
mod lz4;
#[path = "../cci.rs"]
mod cci;
#[path = "../cciw.rs"]
mod cciw;
#[path = "../sys.rs"]
mod sys;

use std::collections::HashSet;
use std::ffi::{OsStr, OsString};
use std::fs::{self, File, OpenOptions};
use std::io;
use std::path::{Path, PathBuf};
use std::process::exit;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

use sys::FileAt;

const SECTOR: u64 = 2048;
const REDUMP_GAME_PARTITION: u64 = 0x18300000;
const VOLUME_SECTOR: u64 = 32;
const MAGIC: &[u8; 20] = b"MICROSOFT*XBOX*MEDIA";
const PIECE: u64 = 8 << 20; // work item
const BUF: usize = 4 << 20;

fn fail(msg: impl std::fmt::Display) -> ! {
    eprintln!("xvbx: {msg}");
    exit(1);
}

#[cfg(target_os = "linux")]
extern "C" {
    fn copy_file_range(fd_in: i32, off_in: *mut i64, fd_out: i32, off_out: *mut i64, len: usize, flags: u32) -> isize;
}
#[cfg(target_os = "linux")]
static NO_CFR: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

thread_local! {
    static SCRATCH: std::cell::RefCell<Vec<u8>> = std::cell::RefCell::new(vec![0u8; BUF]);
}

/// Copies len bytes between plain files, in the kernel when it can (Linux).
fn copy_range(src: &File, mut so: u64, dst: &File, mut d: u64, mut len: u64) -> io::Result<()> {
    #[cfg(target_os = "linux")]
    while len > 0 && !NO_CFR.load(Ordering::Relaxed) {
        let (mut a, mut b) = (so as i64, d as i64);
        use std::os::unix::io::AsRawFd;
        let n = unsafe { copy_file_range(src.as_raw_fd(), &mut a, dst.as_raw_fd(), &mut b, len.min(1 << 30) as usize, 0) };
        if n > 0 {
            (so, d, len) = (so + n as u64, d + n as u64, len - n as u64);
            continue;
        }
        if n == 0 {
            return Err(io::ErrorKind::UnexpectedEof.into());
        }
        match io::Error::last_os_error().raw_os_error() {
            Some(4) => continue,                         // EINTR
            Some(18 | 22 | 38 | 95 | 1) => NO_CFR.store(true, Ordering::Relaxed), // EXDEV EINVAL ENOSYS EOPNOTSUPP EPERM
            _ => return Err(io::Error::last_os_error()),
        }
    }
    SCRATCH.with(|b| {
        let buf = &mut b.borrow_mut()[..];
        while len > 0 {
            let n = len.min(buf.len() as u64) as usize;
            src.read_exact_at(&mut buf[..n], so)?;
            dst.write_all_at(&buf[..n], d)?;
            (so, d, len) = (so + n as u64, d + n as u64, len - n as u64);
        }
        Ok(())
    })
}

// ---------------------------------------------------------------- sources

enum Image {
    Iso { file: File, base: u64, size: u64 },
    Cci { cci: cci::Cci, base: u64 },
}

impl Image {
    fn open(path: &Path) -> Result<Image, String> {
        let err = |e: io::Error| format!("{}: {e}", path.display());
        let name = path.to_string_lossy();
        let mut img = if name.to_ascii_lowercase().ends_with(".cci") {
            let lower = name.to_ascii_lowercase();
            // name.1.cci, or name.cci when only its parts exist: name.1.cci, name.2.cci, ...
            let stem = if lower.ends_with(".1.cci") {
                Some(&name[..name.len() - 6])
            } else if !path.exists() {
                Some(&name[..name.len() - 4])
            } else {
                None
            };
            let paths: Vec<PathBuf> = match stem {
                Some(stem) => (1..).map(|n| PathBuf::from(format!("{stem}.{n}.cci"))).take_while(|p| p.exists()).collect(),
                None => vec![path.to_path_buf()],
            };
            if paths.is_empty() {
                return Err(format!("{}: no such file, nor a split set of it", path.display()));
            }
            Image::Cci { cci: cci::Cci::open(&paths).map_err(err)?, base: 0 }
        } else {
            let file = File::open(path).map_err(err)?;
            let size = file.metadata().map_err(err)?.len();
            Image::Iso { file, base: 0, size }
        };
        for base in [0, REDUMP_GAME_PARTITION] {
            let mut m = [0u8; 20];
            match &mut img {
                Image::Iso { base: b, .. } | Image::Cci { base: b, .. } => *b = base,
            }
            if img.read(&mut m, VOLUME_SECTOR * SECTOR).is_ok() && &m == MAGIC {
                return Ok(img);
            }
        }
        Err(format!("{}: no Xbox filesystem (not an XISO, redump image or CCI of one)", path.display()))
    }

    /// Reads game-partition bytes.
    fn read(&self, buf: &mut [u8], off: u64) -> io::Result<()> {
        match self {
            Image::Iso { file, base, .. } => file.read_exact_at(buf, base + off),
            Image::Cci { cci, base } => cci.read_at(buf, base + off),
        }
    }

    fn size(&self) -> u64 {
        match self {
            Image::Iso { size, base, .. } => size - base,
            Image::Cci { cci, base } => cci.size - base,
        }
    }
}

#[derive(Clone)]
enum Src {
    Image(u64), // byte offset in the game partition
    Path(PathBuf),
}

enum Kind {
    Dir(Vec<Node>),
    File { size: u64, src: Src },
}

struct Node {
    name: Vec<u8>,
    kind: Kind,
}

fn le16(d: &[u8], i: usize) -> usize {
    u16::from_le_bytes([d[i], d[i + 1]]) as usize
}
fn le32(d: &[u8], i: usize) -> u32 {
    u32::from_le_bytes(d[i..i + 4].try_into().unwrap())
}

fn read_dir(img: &Image, sector: u32, size: u32, depth: u32, seen: &mut HashSet<u32>) -> Result<Vec<Node>, String> {
    let mut out = Vec::new();
    if size == 0 || depth > 64 || !seen.insert(sector) {
        return Ok(out);
    }
    let mut data = vec![0u8; size as usize];
    img.read(&mut data, sector as u64 * SECTOR).map_err(|e| format!("directory at sector {sector}: {e}"))?;
    let mut stack = vec![0usize];
    let mut visited = HashSet::new();
    while let Some(off) = stack.pop() {
        let p = off * 4;
        if !visited.insert(off) || p + 14 > data.len() {
            continue;
        }
        let e = &data[p..p + 14];
        if e.iter().all(|&b| b == 0xFF) || e.iter().all(|&b| b == 0) {
            continue;
        }
        let (left, right, start, bytes, attrib, nl) = (le16(e, 0), le16(e, 2), le32(e, 4), le32(e, 8), e[12], e[13] as usize);
        for c in [left, right] {
            if c != 0 {
                stack.push(c);
            }
        }
        if nl == 0 || p + 14 + nl > data.len() {
            continue;
        }
        let name = data[p + 14..p + 14 + nl].to_vec();
        if name.contains(&b'/') || name.contains(&0) || name == b"." || name == b".." {
            return Err(format!("bad file name {:?}", String::from_utf8_lossy(&name)));
        }
        let kind = if attrib & 0x10 != 0 {
            Kind::Dir(read_dir(img, start, bytes, depth + 1, seen)?)
        } else {
            if bytes > 0 && start as u64 * SECTOR + bytes as u64 > img.size() {
                return Err(format!("{} runs past the end of the image (truncated?)", String::from_utf8_lossy(&name)));
            }
            Kind::File { size: bytes as u64, src: Src::Image(start as u64 * SECTOR) }
        };
        out.push(Node { name, kind });
    }
    Ok(out)
}

fn read_image(img: &Image) -> Result<Vec<Node>, String> {
    let mut vd = [0u8; 28];
    img.read(&mut vd, VOLUME_SECTOR * SECTOR).map_err(|e| e.to_string())?;
    read_dir(img, le32(&vd, 20), le32(&vd, 24), 0, &mut HashSet::new())
}

/// A file's name as an image holds it.
#[cfg(unix)]
fn name_bytes(name: &OsStr) -> Result<Vec<u8>, String> {
    use std::os::unix::ffi::OsStrExt;
    Ok(name.as_bytes().to_vec())
}

#[cfg(windows)]
fn name_bytes(name: &OsStr) -> Result<Vec<u8>, String> {
    name.to_str().map(|s| s.as_bytes().to_vec()).ok_or_else(|| "name is not valid Unicode".to_string())
}

/// The name to extract a file under (read_dir has refused "/", "." and "..").
#[cfg(unix)]
fn file_name(name: &[u8]) -> Result<OsString, String> {
    use std::os::unix::ffi::OsStringExt;
    Ok(OsString::from_vec(name.to_vec()))
}

/// Windows would take "..\x" or "C:x" out of the directory extracted to.
#[cfg(windows)]
fn file_name(name: &[u8]) -> Result<OsString, String> {
    match std::str::from_utf8(name) {
        Ok(s) if !s.contains(['\\', ':']) => Ok(s.into()),
        _ => Err(format!("{:?} cannot be a file name on Windows", String::from_utf8_lossy(name))),
    }
}

fn scan_dir(path: &Path) -> Result<Vec<Node>, String> {
    let err = |e: io::Error| format!("{}: {e}", path.display());
    let mut out = Vec::new();
    for ent in fs::read_dir(path).map_err(err)? {
        let ent = ent.map_err(err)?;
        let p = ent.path();
        let name = name_bytes(&ent.file_name()).map_err(|e| format!("{}: {e}", p.display()))?;
        if name.len() > 255 {
            return Err(format!("{}: name longer than 255 bytes", p.display()));
        }
        let meta = fs::metadata(&p).map_err(|e| format!("{}: {e}", p.display()))?;
        let kind = if meta.is_dir() {
            Kind::Dir(scan_dir(&p)?)
        } else if meta.is_file() {
            if meta.len() > u32::MAX as u64 {
                return Err(format!("{}: larger than 4 GiB, XDVDFS cannot hold it", p.display()));
            }
            Kind::File { size: meta.len(), src: Src::Path(p) }
        } else {
            continue;
        };
        out.push(Node { name, kind });
    }
    Ok(out)
}

// ---------------------------------------------------------------- copying

struct Job {
    src: Src,
    src_off: u64,
    dst: usize, // destination file index
    dst_off: u64,
    len: u64,
}

fn pieces(src: &Src, size: u64, dst: usize, dst_base: u64, jobs: &mut Vec<Job>) {
    let mut at = 0;
    while at < size {
        let len = PIECE.min(size - at);
        let src_off = match src {
            Src::Image(o) => o + at,
            Src::Path(_) => at,
        };
        jobs.push(Job { src: src.clone(), src_off, dst, dst_off: dst_base + at, len });
        at += len;
    }
}

/// Runs the jobs on `threads` threads with a progress line.
fn run_jobs(jobs: &[Job], img: Option<&Image>, dst: &(dyn Fn(usize) -> io::Result<File> + Sync), threads: usize) -> Result<(), String> {
    let total: u64 = jobs.iter().map(|j| j.len).sum();
    let (next, done, bytes) = (AtomicUsize::new(0), AtomicUsize::new(0), AtomicU64::new(0));
    let failed = std::sync::Mutex::new(None::<String>);
    let t0 = Instant::now();
    std::thread::scope(|s| {
        for _ in 0..threads {
            s.spawn(|| {
                let mut open_dst: Option<(usize, File)> = None;
                let mut open_src: Option<(PathBuf, File)> = None;
                loop {
                    let i = next.fetch_add(1, Ordering::Relaxed);
                    if i >= jobs.len() || failed.lock().unwrap().is_some() {
                        break;
                    }
                    let j = &jobs[i];
                    let r = (|| -> io::Result<()> {
                        if open_dst.as_ref().map(|d| d.0) != Some(j.dst) {
                            open_dst = Some((j.dst, dst(j.dst)?));
                        }
                        let out = &open_dst.as_ref().unwrap().1;
                        match (&j.src, img) {
                            (Src::Path(p), _) => {
                                if open_src.as_ref().map(|s| &s.0) != Some(p) {
                                    open_src = Some((p.clone(), File::open(p)?));
                                }
                                copy_range(&open_src.as_ref().unwrap().1, j.src_off, out, j.dst_off, j.len)
                            }
                            (Src::Image(_), Some(Image::Iso { file, base, .. })) => copy_range(file, base + j.src_off, out, j.dst_off, j.len),
                            (Src::Image(_), Some(im)) => SCRATCH.with(|b| {
                                let buf = &mut b.borrow_mut()[..];
                                let mut at = 0;
                                while at < j.len {
                                    let n = (j.len - at).min(buf.len() as u64) as usize;
                                    im.read(&mut buf[..n], j.src_off + at)?;
                                    out.write_all_at(&buf[..n], j.dst_off + at)?;
                                    at += n as u64;
                                }
                                Ok(())
                            }),
                            (Src::Image(_), None) => unreachable!(),
                        }
                    })();
                    if let Err(e) = r {
                        failed.lock().unwrap().get_or_insert(e.to_string());
                    }
                    bytes.fetch_add(j.len, Ordering::Relaxed);
                }
                done.fetch_add(1, Ordering::Relaxed);
            });
        }
        let mut shown = Instant::now();
        while done.load(Ordering::Relaxed) < threads {
            std::thread::sleep(Duration::from_millis(5));
            if shown.elapsed() < Duration::from_millis(250) {
                continue;
            }
            shown = Instant::now();
            let b = bytes.load(Ordering::Relaxed);
            eprint!(
                "\r{:3}%  {} / {} MiB  {:.0} MiB/s ",
                b * 100 / total.max(1),
                b >> 20,
                total >> 20,
                (b >> 20) as f64 / t0.elapsed().as_secs_f64().max(0.001)
            );
        }
    });
    eprintln!();
    match failed.into_inner().unwrap() {
        Some(e) => Err(e),
        None => Ok(()),
    }
}

// ---------------------------------------------------------------- extract

fn extract(img: &Image, tree: &[Node], out: &Path, threads: usize) -> Result<(), String> {
    let mut files = Vec::new();
    let mut jobs = Vec::new();
    fn walk(nodes: &[Node], dir: &Path, files: &mut Vec<PathBuf>, jobs: &mut Vec<Job>) -> Result<(), String> {
        fs::create_dir_all(dir).map_err(|e| format!("{}: {e}", dir.display()))?;
        for n in nodes {
            let p = dir.join(file_name(&n.name)?);
            match &n.kind {
                Kind::Dir(c) => walk(c, &p, files, jobs)?,
                Kind::File { size, src } => {
                    let f = File::create(&p).map_err(|e| format!("{}: {e}", p.display()))?;
                    f.set_len(*size).map_err(|e| format!("{}: {e}", p.display()))?;
                    pieces(src, *size, files.len(), 0, jobs);
                    files.push(p);
                }
            }
        }
        Ok(())
    }
    walk(tree, out, &mut files, &mut jobs)?;
    eprintln!("{} files", files.len());
    let open = |i: usize| OpenOptions::new().write(true).open(&files[i]);
    run_jobs(&jobs, Some(img), &open, threads)
}

// ---------------------------------------------------------------- build

/// Case-insensitive order the kernel's directory search uses.
fn key(name: &[u8]) -> Vec<u8> {
    name.iter().map(|c| c.to_ascii_uppercase()).collect()
}

struct Layout {
    tables: Vec<(u64, Vec<u8>)>, // (sector, bytes) of the volume descriptor and every directory
    files: Vec<(u64, u64, Src)>, // (sector, size, source)
    sectors: u64,
}

/// One directory table: entries in a balanced binary tree, laid out in
/// preorder, no entry crossing a sector. `place[i]` = (start sector, size, attrib).
fn dir_table(names: &[&[u8]], place: &[(u32, u32, u8)]) -> Vec<u8> {
    if names.is_empty() {
        return vec![0xFF; SECTOR as usize];
    }
    // preorder with children: (index, left, right)
    fn pre(lo: usize, hi: usize, out: &mut Vec<(usize, Option<usize>, Option<usize>)>) -> Option<usize> {
        if lo >= hi {
            return None;
        }
        let mid = (lo + hi) / 2;
        let at = out.len();
        out.push((mid, None, None));
        out[at].1 = pre(lo, mid, out);
        out[at].2 = pre(mid + 1, hi, out);
        Some(mid)
    }
    let mut order = Vec::new();
    pre(0, names.len(), &mut order);
    let mut off = vec![0usize; names.len()];
    let mut pos = 0usize;
    for &(i, ..) in &order {
        let len = (14 + names[i].len()).next_multiple_of(4);
        if pos / 2048 != (pos + len - 1) / 2048 {
            pos = pos.next_multiple_of(2048);
        }
        off[i] = pos;
        pos += len;
    }
    let mut t = vec![0xFFu8; pos.next_multiple_of(2048)];
    for &(i, l, r) in &order {
        let p = off[i];
        let (start, size, attrib) = place[i];
        let e = &mut t[p..p + 14 + names[i].len()];
        e[0..2].copy_from_slice(&(l.map_or(0, |l| off[l] / 4) as u16).to_le_bytes());
        e[2..4].copy_from_slice(&(r.map_or(0, |r| off[r] / 4) as u16).to_le_bytes());
        e[4..8].copy_from_slice(&start.to_le_bytes());
        e[8..12].copy_from_slice(&size.to_le_bytes());
        e[12] = attrib;
        e[13] = names[i].len() as u8;
        e[14..].copy_from_slice(names[i]);
        // the rest of the 4-byte padding stays 0xFF, as in Microsoft's images
    }
    t
}

fn table_size(names: &[&[u8]]) -> u64 {
    dir_table(names, &vec![(0, 0, 0); names.len()]).len() as u64
}

fn layout(mut tree: Vec<Node>) -> Result<Layout, String> {
    // Sort every directory and check for names that collide case-insensitively.
    fn sort(nodes: &mut Vec<Node>) -> Result<(), String> {
        nodes.sort_by_cached_key(|n| key(&n.name));
        for w in nodes.windows(2) {
            if key(&w[0].name) == key(&w[1].name) {
                return Err(format!("{:?} and {:?} differ only in case", String::from_utf8_lossy(&w[0].name), String::from_utf8_lossy(&w[1].name)));
            }
        }
        for n in nodes.iter_mut() {
            if n.name.len() > 255 {
                return Err(format!("name longer than 255 bytes: {}", String::from_utf8_lossy(&n.name)));
            }
            if let Kind::Dir(c) = &mut n.kind {
                sort(c)?;
            }
        }
        Ok(())
    }
    sort(&mut tree)?;

    // Directories first (breadth-first), then the files depth-first.
    let mut next = VOLUME_SECTOR + 2;
    let mut dir_at: Vec<(u64, u64)> = Vec::new(); // per directory, breadth-first: (sector, bytes)
    let mut queue: std::collections::VecDeque<&Vec<Node>> = [&tree].into();
    while let Some(d) = queue.pop_front() {
        let names: Vec<&[u8]> = d.iter().map(|n| &n.name[..]).collect();
        let bytes = table_size(&names);
        // Entries point at each other in 4-byte units, 16 bits.
        if bytes > 4 << 16 {
            return Err(format!("a directory of {} entries is too large for XDVDFS (256 KiB)", d.len()));
        }
        dir_at.push((next, bytes));
        next += bytes / SECTOR;
        for n in d {
            if let Kind::Dir(c) = &n.kind {
                queue.push_back(c);
            }
        }
    }
    let mut files = Vec::new();
    let mut file_at = std::collections::HashMap::new(); // node address -> sector
    fn place_files<'a>(d: &'a [Node], next: &mut u64, files: &mut Vec<(u64, u64, Src)>, at: &mut std::collections::HashMap<*const Node, u64>) {
        for n in d {
            if let Kind::File { size, src } = &n.kind {
                if *size > 0 {
                    at.insert(n as *const Node, *next);
                    files.push((*next, *size, src.clone()));
                    *next += size.div_ceil(SECTOR);
                }
            }
        }
        for n in d {
            if let Kind::Dir(c) = &n.kind {
                place_files(c, next, files, at);
            }
        }
    }
    place_files(&tree, &mut next, &mut files, &mut file_at);
    if next > u32::MAX as u64 {
        return Err("image too large for XDVDFS".into());
    }
    let sectors = next.next_multiple_of(32);

    // Write the tables now that everything has a place (same breadth-first order).
    let mut tables = Vec::new();
    let mut vd = vec![0u8; 2 * SECTOR as usize];
    vd[0..20].copy_from_slice(MAGIC);
    vd[20..24].copy_from_slice(&(dir_at[0].0 as u32).to_le_bytes());
    vd[24..28].copy_from_slice(&(dir_at[0].1 as u32).to_le_bytes());
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_secs());
    vd[28..36].copy_from_slice(&((now + 11_644_473_600) * 10_000_000).to_le_bytes());
    vd[0x7EC..0x800].copy_from_slice(MAGIC);
    tables.push((VOLUME_SECTOR, vd));
    let mut queue: std::collections::VecDeque<&Vec<Node>> = [&tree].into();
    let mut k = 0;
    let mut child = 1; // breadth-first index of the next subdirectory
    while let Some(d) = queue.pop_front() {
        let names: Vec<&[u8]> = d.iter().map(|n| &n.name[..]).collect();
        let place: Vec<(u32, u32, u8)> = d
            .iter()
            .map(|n| match &n.kind {
                Kind::Dir(c) => {
                    queue.push_back(c);
                    let (s, b) = dir_at[child];
                    child += 1;
                    (s as u32, b as u32, 0x10)
                }
                Kind::File { size, .. } => (*file_at.get(&(n as *const Node)).unwrap_or(&0) as u32, *size as u32, 0x20),
            })
            .collect();
        tables.push((dir_at[k].0, dir_table(&names, &place)));
        k += 1;
    }
    Ok(Layout { tables, files, sectors })
}

/// Reads sectors of the image a layout describes.
fn read_layout(l: &Layout, img: Option<&Image>, first: u64, buf: &mut [u8]) -> Result<(), String> {
    buf.fill(0);
    let (lo, hi) = (first * SECTOR, first * SECTOR + buf.len() as u64);
    let mut copy = |at: u64, len: u64, read: &mut dyn FnMut(&mut [u8], u64) -> io::Result<()>| -> Result<(), String> {
        let (s, e) = (at.max(lo), (at + len).min(hi));
        if s < e {
            read(&mut buf[(s - lo) as usize..(e - lo) as usize], s - at).map_err(|e| e.to_string())?;
        }
        Ok(())
    };
    for (sector, t) in &l.tables {
        copy(sector * SECTOR, t.len() as u64, &mut |b, o| {
            b.copy_from_slice(&t[o as usize..o as usize + b.len()]);
            Ok(())
        })?;
    }
    let i = l.files.partition_point(|f| (f.0 + f.1.div_ceil(SECTOR)) * SECTOR <= lo);
    for (sector, size, src) in &l.files[i..] {
        if sector * SECTOR >= hi {
            break;
        }
        copy(sector * SECTOR, *size, &mut |b, o| match src {
            Src::Image(base) => img.unwrap().read(b, base + o),
            Src::Path(p) => File::open(p)?.read_exact_at(b, o),
        })?;
    }
    Ok(())
}

fn build(l: Layout, img: Option<&Image>, out: &Path, split: bool, threads: usize) -> Result<(), String> {
    eprintln!("{} files, {} MiB", l.files.len(), l.sectors * SECTOR >> 20);
    if out.extension().is_some_and(|e| e.eq_ignore_ascii_case("cci")) {
        let read = |first: u64, buf: &mut [u8]| read_layout(&l, img, first, buf);
        for name in cciw::write(&read, None, l.sectors, out, split, threads)? {
            println!("{}  {} MiB", name.display(), fs::metadata(&name).map_or(0, |m| m.len()) >> 20);
        }
        return Ok(());
    }
    let tmp = PathBuf::from(format!("{}.tmp", out.display()));
    let r = (|| {
        let f = File::create(&tmp).map_err(|e| format!("{}: {e}", tmp.display()))?;
        f.set_len(l.sectors * SECTOR).map_err(|e| e.to_string())?;
        for (sector, t) in &l.tables {
            f.write_all_at(t, sector * SECTOR).map_err(|e| e.to_string())?;
        }
        let mut jobs = Vec::new();
        for (sector, size, src) in &l.files {
            pieces(src, *size, 0, sector * SECTOR, &mut jobs);
        }
        let open = |_| OpenOptions::new().write(true).open(&tmp);
        run_jobs(&jobs, img, &open, threads)?;
        fs::rename(&tmp, out).map_err(|e| format!("{}: {e}", out.display()))
    })();
    if r.is_err() {
        let _ = fs::remove_file(&tmp);
    }
    r?;
    println!("{}  {} MiB", out.display(), l.sectors * SECTOR >> 20);
    Ok(())
}

// ---------------------------------------------------------------- main

fn usage() -> ! {
    eprintln!(
        "usage: xvbx x [-j n] <image> [dir]        extract (default dir: image name)\n\
         \x20      xvbx c [-j n] [-s] <dir> [out]      build an image from a directory\n\
         \x20      xvbx r [-j n] [-s] [-a] <image> [out]  rebuild an image, files packed tightly\n\
         <image>: XISO, redump image or CCI (name.1.cci for a split set).\n\
         [out] ending in .cci is written as CCI, otherwise XISO (default: <name>.iso).\n\
         \x20 -s  CCI: split into parts below 4 GiB (FATX)\n\
         \x20 -a  r: copy the game partition as is, every sector (no repacking)\n\
         \x20 -j  threads (default: all cores)"
    );
    exit(2);
}

/// "game.1.cci" -> "game", "game.iso" -> "game"
fn base_name(p: &Path) -> PathBuf {
    let s = p.to_string_lossy();
    let l = s.to_ascii_lowercase();
    for ext in [".1.cci", ".cci", ".iso", ".xiso"] {
        if l.ends_with(ext) {
            return PathBuf::from(&s[..s.len() - ext.len()]);
        }
    }
    p.to_path_buf()
}

fn main() {
    let mut args = std::env::args().skip(1);
    let cmd = args.next().unwrap_or_else(|| usage());
    let (mut split, mut all, mut threads, mut paths) = (false, false, 0usize, Vec::new());
    while let Some(a) = args.next() {
        match a.as_str() {
            "-s" => split = true,
            "-a" => all = true,
            "-j" => threads = args.next().and_then(|n| n.parse().ok()).filter(|&n| n > 0).unwrap_or_else(|| usage()),
            "-h" | "--help" => usage(),
            _ if a.starts_with('-') => usage(),
            _ => paths.push(PathBuf::from(a)),
        }
    }
    if paths.is_empty() || paths.len() > 2 {
        usage();
    }
    if threads == 0 {
        threads = std::thread::available_parallelism().map_or(1, |n| n.get());
    }
    let input = &paths[0];
    let t0 = Instant::now();
    let r = match cmd.as_str() {
        "x" => (|| {
            let img = Image::open(input)?;
            let out = paths.get(1).cloned().unwrap_or_else(|| base_name(input));
            if out.exists() && fs::read_dir(&out).map_or(true, |mut d| d.next().is_some()) {
                return Err(format!("{}: exists and is not an empty directory", out.display()));
            }
            extract(&img, &read_image(&img)?, &out, threads)
        })(),
        "c" | "r" => (|| {
            let out = paths.get(1).cloned().unwrap_or_else(|| {
                let b = base_name(input.to_string_lossy().trim_end_matches(std::path::is_separator).as_ref());
                PathBuf::from(format!("{}{}.iso", b.display(), if cmd == "r" { ".rebuilt" } else { "" }))
            });
            if out.exists() && fs::canonicalize(&out).ok() == fs::canonicalize(input).ok() {
                return Err("output is the input".into());
            }
            if cmd == "c" {
                build(layout(scan_dir(input)?)?, None, &out, split, threads)
            } else {
                let img = Image::open(input)?;
                let l = if all {
                    // the game partition as one piece: every sector, where it was
                    let sectors = img.size() / SECTOR;
                    Layout { tables: Vec::new(), files: vec![(0, sectors * SECTOR, Src::Image(0))], sectors }
                } else {
                    layout(read_image(&img)?)?
                };
                build(l, Some(&img), &out, split, threads)
            }
        })(),
        _ => usage(),
    };
    if let Err(e) = r {
        fail(e);
    }
    eprintln!("done in {:.1} s", t0.elapsed().as_secs_f64());
}
