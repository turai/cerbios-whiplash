// SPDX-License-Identifier: GPL-3.0-or-later
//! xvbx: extracts and rebuilds Xbox disc images, on all cores.
//!   xvbx x <image> [dir]           extract the files
//!   xvbx c [-s] <dir> [out]        build an image from a directory
//!   xvbx r [options] <image> [out] rebuild: repack the files tightly, or with
//!                                  -a, -z or -t keep the layout
//!   xvbx b [options] <dir> <dir>   rebuild every image in a directory
//!   xvbx d <a> <b>                 compare the files of two images
//!   xvbx i [-l] <image>            title and sizes (-l: every file)
//!   xvbx h <image>                 SHA-256
//!
//! <image> is an XISO, a redump image (game partition; also of an Xbox 360
//! disc, XGD2 or XGD3) or a CCI; name.1.iso or
//! name.1.cci opens a split set. [out] ending in .cci is written as CCI (LZ4,
//! every sector checked), anything else as XISO; -s splits either for FATX. A
//! rebuild keeps only the files: padding, video partition and unused sectors
//! go. Copies between plain files use copy_file_range (block cloning on ZFS,
//! btrfs, XFS); files are cut into 8 MiB pieces so one big file uses all cores.

#[path = "../lz4.rs"]
mod lz4;
#[path = "../cci.rs"]
mod cci;
#[path = "../cciw.rs"]
mod cciw;
#[path = "../mounter.rs"]
mod mounter;
#[path = "../parts.rs"]
mod parts;
#[path = "../sha256.rs"]
mod sha256;
#[path = "../sys.rs"]
mod sys;

use std::collections::{BTreeMap, HashSet};
use std::ffi::{OsStr, OsString};
use std::fs::{self, File, OpenOptions};
use std::io;
use std::path::{Path, PathBuf};
use std::process::exit;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

use parts::{Parts, GAME_DATA, PART_SIZE};
use sys::FileAt;

const SECTOR: u64 = 2048;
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
    fn fallocate(fd: i32, mode: i32, offset: i64, len: i64) -> i32;
    fn fstatfs(fd: i32, buf: *mut i64) -> i32;
}
#[cfg(target_os = "linux")]
static NO_CFR: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

thread_local! {
    static SCRATCH: std::cell::RefCell<Vec<u8>> = std::cell::RefCell::new(vec![0u8; BUF]);
}

/// Creates a file that `size` bytes will be written to, about in order.
/// Setting its length first costs nothing where files can have holes. FAT has
/// none, and Linux would fill the whole file with zeros: there the space is only
/// reserved, and the file grows as it is written.
fn create_sized(path: &Path, size: u64) -> io::Result<()> {
    let file = File::create(path)?;
    #[cfg(target_os = "linux")]
    {
        use std::os::unix::io::AsRawFd;
        const MSDOS_SUPER_MAGIC: i64 = 0x4d44;
        const FALLOC_FL_KEEP_SIZE: i32 = 1;
        let mut fs = [0i64; 64]; // struct statfs (120 bytes), its type first
        if unsafe { fstatfs(file.as_raw_fd(), fs.as_mut_ptr()) } == 0 && fs[0] == MSDOS_SUPER_MAGIC {
            if size > u32::MAX as u64 {
                return Err(io::Error::other("FAT holds no file of 4 GiB or more; split it with -s"));
            }
            if size > 0 && unsafe { fallocate(file.as_raw_fd(), FALLOC_FL_KEEP_SIZE, 0, size as i64) } != 0 {
                let e = io::Error::last_os_error();
                if e.kind() == io::ErrorKind::StorageFull {
                    return Err(e);
                } // otherwise it goes without
            }
            return Ok(());
        }
    }
    file.set_len(size)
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

/// An image's files: the path itself, or a split set's parts in order. The
/// set is opened by name.1.<ext>, or by name.<ext> when only its parts exist.
fn image_files(path: &Path, ext: &str) -> Vec<PathBuf> {
    let name = path.to_string_lossy();
    let lower = name.to_ascii_lowercase();
    let stem = if lower.ends_with(&format!(".1.{ext}")) {
        &name[..name.len() - ext.len() - 3]
    } else if lower.ends_with(&format!(".{ext}")) && !path.exists() {
        &name[..name.len() - ext.len() - 1]
    } else {
        return vec![path.to_path_buf()];
    };
    let given = &name[name.len() - ext.len()..]; // as the user spelled it
    let mut files: Vec<PathBuf> = (1..).map(|n| PathBuf::from(format!("{stem}.{n}.{given}"))).take_while(|p| p.exists()).collect();
    if ext == "iso" && files.len() > 1 && !parts::continues(files[1..].iter().map(|p| p.as_path())) {
        files.truncate(1); // "Game v1.1.iso", with a "Game v1.2.iso" next to it
    }
    files
}

/// The game partition's length in a 360 redump image, by where it starts. The
/// rest of the video partition follows it. None: up to the image's end.
fn partition_360(base: u64) -> Option<u64> {
    match base {
        0x0FD9_0000 => Some(0x1_B388_0000), // XGD2
        0x0208_0000 => Some(0x2_0451_0000), // XGD3
        _ => None,
    }
}

fn is_cci(path: &Path) -> bool {
    path.extension().is_some_and(|e| e.eq_ignore_ascii_case("cci"))
}

fn input_files(path: &Path) -> Vec<PathBuf> {
    image_files(path, if is_cci(path) { "cci" } else { "iso" })
}

enum Image {
    Iso { parts: Parts, base: u64 },
    Cci { cci: cci::Cci, base: u64 },
}

impl Image {
    fn open(path: &Path) -> Result<Image, String> {
        let err = |e: io::Error| format!("{}: {e}", path.display());
        let paths = input_files(path);
        if paths.is_empty() {
            return Err(format!("{}: no such file, nor a split set of it", path.display()));
        }
        let mut img = if is_cci(path) {
            Image::Cci { cci: cci::Cci::open(&paths).map_err(err)?, base: 0 }
        } else {
            Image::Iso { parts: Parts::open(&paths).map_err(err)?, base: 0 }
        };
        for base in GAME_DATA {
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
            Image::Iso { parts, base } => parts.read_at(buf, base + off),
            Image::Cci { cci, base } => cci.read_at(buf, base + off),
        }
    }

    fn base(&self) -> u64 {
        match self {
            Image::Iso { base, .. } | Image::Cci { base, .. } => *base,
        }
    }

    /// The size of the whole image, video partition included.
    fn whole_size(&self) -> u64 {
        match self {
            Image::Iso { parts, .. } => parts.size(),
            Image::Cci { cci, .. } => cci.size,
        }
    }

    /// The size of the game partition.
    fn size(&self) -> u64 {
        let rest = self.whole_size() - self.base();
        partition_360(self.base()).map_or(rest, |n| n.min(rest))
    }
}

#[derive(Clone)]
enum Src {
    Image(u64), // byte offset in the game partition
    Path(PathBuf),
}

fn read_src(img: Option<&Image>, src: &Src, buf: &mut [u8], off: u64) -> io::Result<()> {
    match src {
        Src::Image(at) => img.unwrap().read(buf, at + off),
        Src::Path(p) => File::open(p)?.read_exact_at(buf, off),
    }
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

fn read_dir(img: &Image, sector: u32, size: u32, depth: u32, seen: &mut HashSet<u32>, used: &mut Vec<(u64, u64)>) -> Result<Vec<Node>, String> {
    let mut out = Vec::new();
    if size == 0 || depth > 64 || !seen.insert(sector) {
        return Ok(out);
    }
    used.push((sector as u64 * SECTOR, size as u64));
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
            Kind::Dir(read_dir(img, start, bytes, depth + 1, seen, used)?)
        } else {
            if bytes > 0 && start as u64 * SECTOR + bytes as u64 > img.size() {
                return Err(format!("{} runs past the end of the image (truncated?)", String::from_utf8_lossy(&name)));
            }
            used.push((start as u64 * SECTOR, bytes as u64));
            Kind::File { size: bytes as u64, src: Src::Image(start as u64 * SECTOR) }
        };
        out.push(Node { name, kind });
    }
    Ok(out)
}

/// The files, and the byte ranges they, the directories and the volume
/// descriptor take up.
fn read_image(img: &Image) -> Result<(Vec<Node>, Vec<(u64, u64)>), String> {
    let mut vd = [0u8; 28];
    img.read(&mut vd, VOLUME_SECTOR * SECTOR).map_err(|e| e.to_string())?;
    let mut used = vec![(VOLUME_SECTOR * SECTOR, 2 * SECTOR)];
    let tree = read_dir(img, le32(&vd, 20), le32(&vd, 24), 0, &mut HashSet::new(), &mut used)?;
    Ok((tree, used))
}

/// Whether this is an Xbox 360 game: by its disc's layout, or its program.
fn is_360(img: Option<&Image>, tree: &[Node]) -> bool {
    img.is_some_and(|i| partition_360(i.base()).is_some()) || tree.iter().any(|n| n.name.eq_ignore_ascii_case(b"default.xex"))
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

type Worker<'a> = Box<dyn FnMut(usize) -> io::Result<()> + 'a>;

/// Runs jobs of these sizes on `threads` threads with a progress line. Each
/// thread makes itself a worker, which keeps files open from job to job.
fn run_all<'a>(sizes: &[u64], threads: usize, worker: &(dyn Fn() -> Worker<'a> + Sync)) -> Result<(), String> {
    let total: u64 = sizes.iter().sum();
    let (next, done, bytes) = (AtomicUsize::new(0), AtomicUsize::new(0), AtomicU64::new(0));
    let failed = std::sync::Mutex::new(None::<String>);
    let t0 = Instant::now();
    std::thread::scope(|s| {
        for _ in 0..threads {
            s.spawn(|| {
                let mut work = worker();
                loop {
                    let i = next.fetch_add(1, Ordering::Relaxed);
                    if i >= sizes.len() || failed.lock().unwrap().is_some() {
                        break;
                    }
                    if let Err(e) = work(i) {
                        failed.lock().unwrap().get_or_insert(e.to_string());
                    }
                    bytes.fetch_add(sizes[i], Ordering::Relaxed);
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
            progress(bytes.load(Ordering::Relaxed), total, t0);
        }
    });
    eprintln!();
    match failed.into_inner().unwrap() {
        Some(e) => Err(e),
        None => Ok(()),
    }
}

fn progress(done: u64, total: u64, t0: Instant) {
    let speed = (done >> 20) as f64 / t0.elapsed().as_secs_f64().max(0.001);
    eprint!("\r{:3}%  {} / {} MiB  {speed:.0} MiB/s ", done * 100 / total.max(1), done >> 20, total >> 20);
}

/// Copies the jobs' bytes to their destinations.
fn run_jobs(jobs: &[Job], img: Option<&Image>, dst: &(dyn Fn(usize) -> io::Result<File> + Sync), threads: usize) -> Result<(), String> {
    let sizes: Vec<u64> = jobs.iter().map(|j| j.len).collect();
    run_all(&sizes, threads, &|| {
        let mut open_dst: Option<(usize, File)> = None;
        let mut open_src: Option<(PathBuf, File)> = None;
        Box::new(move |i| {
            let j = &jobs[i];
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
                (Src::Image(_), Some(Image::Iso { parts, base })) => {
                    parts.each(base + j.src_off, j.len, &mut |file, o, n, at| copy_range(file, o, out, j.dst_off + at, n))
                }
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
        })
    })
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
                    create_sized(&p, *size).map_err(|e| format!("{}: {e}", p.display()))?;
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
        copy(sector * SECTOR, *size, &mut |b, o| read_src(img, src, b, o))?;
    }
    Ok(())
}

/// Writes the image; returns the number of files it took.
fn build(l: Layout, img: Option<&Image>, out: &Path, split: bool, threads: usize) -> Result<usize, String> {
    eprintln!("{} files, {} MiB", l.files.len(), l.sectors * SECTOR >> 20);
    if is_cci(out) {
        let read = |first: u64, buf: &mut [u8]| read_layout(&l, img, first, buf);
        let names = cciw::write(&read, l.sectors, out, split, threads)?;
        for name in &names {
            println!("{}  {} MiB", name.display(), fs::metadata(name).map_or(0, |m| m.len()) >> 20);
        }
        return Ok(names.len());
    }
    let total = l.sectors * SECTOR;
    let part_size = if split { PART_SIZE } else { total };
    let sizes: Vec<u64> = (0..total.div_ceil(part_size)).map(|k| part_size.min(total - k * part_size)).collect();
    let names: Vec<PathBuf> = match sizes.len() {
        1 => vec![out.to_path_buf()],
        n => (1..=n).map(|n| part_name(out, n)).collect(),
    };
    let tmps: Vec<PathBuf> = names.iter().map(|n| PathBuf::from(format!("{}.tmp", n.display()))).collect();
    let open = |k: usize| OpenOptions::new().write(true).open(&tmps[k]);
    let r = (|| -> Result<(), String> {
        for (tmp, size) in tmps.iter().zip(&sizes) {
            create_sized(tmp, *size).map_err(|e| format!("{}: {e}", tmp.display()))?;
        }
        for (sector, t) in &l.tables {
            for (k, at, from, len) in cut(sector * SECTOR, t.len() as u64, part_size) {
                open(k).and_then(|f| f.write_all_at(&t[from as usize..(from + len) as usize], at)).map_err(|e| e.to_string())?;
            }
        }
        let mut whole = Vec::new();
        for (sector, size, src) in &l.files {
            pieces(src, *size, 0, sector * SECTOR, &mut whole);
        }
        let mut jobs = Vec::new();
        for j in &whole {
            for (dst, dst_off, from, len) in cut(j.dst_off, j.len, part_size) {
                jobs.push(Job { src: j.src.clone(), src_off: j.src_off + from, dst, dst_off, len });
            }
        }
        run_jobs(&jobs, img, &open, threads)?;
        for (k, size) in sizes.iter().enumerate() {
            // up to the end of the image, if no file is there
            open(k).and_then(|f| f.set_len(*size)).map_err(|e| format!("{}: {e}", tmps[k].display()))?;
        }
        for (tmp, name) in tmps.iter().zip(&names) {
            fs::rename(tmp, name).map_err(|e| format!("{}: {e}", name.display()))?;
        }
        Ok(())
    })();
    if r.is_err() {
        for tmp in &tmps {
            let _ = fs::remove_file(tmp);
        }
    }
    r?;
    for (name, size) in names.iter().zip(&sizes) {
        println!("{}  {} MiB", name.display(), size >> 20);
    }
    Ok(names.len())
}

/// Cuts a range of the image at the parts' ends: (part, offset in it, bytes
/// of the range before it, length).
fn cut(off: u64, len: u64, part_size: u64) -> Vec<(usize, u64, u64, u64)> {
    let mut out = Vec::new();
    let mut from = 0;
    while from < len {
        let (k, at) = ((off + from) / part_size, (off + from) % part_size);
        let n = (len - from).min(part_size - at);
        out.push((k as usize, at, from, n));
        from += n;
    }
    out
}

/// Part n of a split output: name.n.cci (as cciw names them) or name.n.iso.
fn part_name(out: &Path, n: usize) -> PathBuf {
    if is_cci(out) {
        PathBuf::from(format!("{}.{n}.cci", out.with_extension("").display()))
    } else {
        PathBuf::from(format!("{}.{n}.iso", base_name(out).display()))
    }
}

fn note_parts(parts: usize, x360: bool) {
    if parts > 2 && !x360 {
        eprintln!("note: {parts} parts, but Cerbios mounts no more than two");
    }
}

// ---------------------------------------------------------------- mounter

/// The files of the mounter for a game: default.xbe, and TitleImage.xbx if
/// the game has a title image.
struct Mounter {
    dir: PathBuf,
    xbe: Vec<u8>,
    image: Option<Vec<u8>>,
}

impl Mounter {
    /// From the game's files, for the folder `out` goes to. Refused if another
    /// default.xbe is there (a game's own, say).
    fn new(img: Option<&Image>, tree: &[Node], out: &Path) -> Result<Mounter, String> {
        if is_360(img, tree) {
            return Err("no mounter (-m) for an Xbox 360 game: it starts original Xbox games only".into());
        }
        let dir = out.parent().map(Path::to_path_buf).unwrap_or_default();
        if dir.file_name().is_some_and(|n| fatx_cut(&n.to_string_lossy(), FATX_NAME) != n.to_string_lossy()) {
            eprintln!("note: FATX cannot hold the folder name {}: use a shorter one on the Xbox", dir.display());
        }
        let path = dir.join("default.xbe");
        if path.exists() && !fs::read(&path).is_ok_and(|x| mounter::is_mounter(&x)) {
            return Err(format!("{} exists and is not a mounter: choose another folder", path.display()));
        }
        let xbe = tree.iter().find(|n| n.name.eq_ignore_ascii_case(b"default.xbe"));
        let game = xbe.and_then(|n| match &n.kind {
            Kind::File { size, src } => mounter::game(&|off, len| {
                let mut buf = vec![0u8; len];
                (off + len as u64 <= *size && read_src(img, src, &mut buf, off).is_ok()).then_some(buf)
            }),
            _ => None,
        });
        let game = game.ok_or("no mounter: the image has no good default.xbe")?;
        if game.title_image.is_none() {
            eprintln!("note: the game has no title image, so its mounter has none");
        }
        Ok(Mounter { dir, xbe: mounter::make(&game), image: game.title_image })
    }

    fn write(&self) -> Result<(), String> {
        for (name, data) in [("default.xbe", Some(&self.xbe)), ("TitleImage.xbx", self.image.as_ref())] {
            if let Some(data) = data {
                let path = self.dir.join(name);
                fs::write(&path, data).map_err(|e| format!("{}: {e}", path.display()))?;
                println!("{}", path.display());
            }
        }
        Ok(())
    }
}

// ---------------------------------------------------------------- rebuild

#[derive(Clone, Copy, PartialEq)]
enum Keep {
    Files,   // repack them tightly
    All,     // every sector, where it was
    Scrub,   // the same, but unused sectors zeroed
    Trimmed, // and cut after the last used one
}

/// The image as it is, without the sectors no file or directory uses.
fn scrubbed(img: &Image, mut used: Vec<(u64, u64)>, trim: bool) -> Layout {
    used.sort_unstable();
    let mut runs: Vec<(u64, u64)> = Vec::new(); // [start, end), whole sectors
    for (at, len) in used {
        let end = (at + len).next_multiple_of(SECTOR).min(img.size());
        match runs.last_mut() {
            Some(r) if at <= r.1 => r.1 = r.1.max(end),
            _ if at < end => runs.push((at, end)),
            _ => {}
        }
    }
    let whole = img.size() / SECTOR;
    let last = runs.last().map_or(0, |r| r.1.div_ceil(SECTOR));
    let sectors = if trim { last.next_multiple_of(2).min(whole) } else { whole };
    Layout { tables: Vec::new(), files: runs.iter().map(|&(s, e)| (s / SECTOR, e - s, Src::Image(s))).collect(), sectors }
}

/// What to make: split or not, and with a mounter or not.
#[derive(Clone, Copy)]
struct Make {
    split: bool,
    mounter: bool,
    threads: usize,
}

fn rebuild(img: &Image, out: &Path, keep: Keep, make: Make) -> Result<(), String> {
    let (tree, used) = read_image(img)?;
    let x360 = is_360(Some(img), &tree);
    let mounter = if make.mounter { Some(Mounter::new(Some(img), &tree, out)?) } else { None };
    if x360 && keep == Keep::Files {
        eprintln!("note: this moves the files of an Xbox 360 game, which is not tested on a console; -t leaves them where they were");
    }
    let l = match keep {
        Keep::Files => layout(tree)?,
        Keep::All => {
            let sectors = img.size() / SECTOR;
            Layout { tables: Vec::new(), files: vec![(0, sectors * SECTOR, Src::Image(0))], sectors }
        }
        _ => scrubbed(img, used, keep == Keep::Trimmed),
    };
    note_parts(build(l, Some(img), out, make.split, make.threads)?, x360);
    mounter.map_or(Ok(()), |m| m.write())
}

fn create(dir: &Path, out: &Path, make: Make) -> Result<(), String> {
    let tree = scan_dir(dir)?;
    let x360 = is_360(None, &tree);
    let mounter = if make.mounter { Some(Mounter::new(None, &tree, out)?) } else { None };
    note_parts(build(layout(tree)?, None, out, make.split, make.threads)?, x360);
    mounter.map_or(Ok(()), |m| m.write())
}

/// The output of c or r for the Xbox's disk (-s, -m): `given`, or named after
/// the input, with a name FATX can hold.
fn fatx_output(given: &Path) -> Result<PathBuf, String> {
    let name = base_name(given).file_name().unwrap_or_default().to_string_lossy().to_string();
    let short = match name.strip_suffix(".rebuilt") {
        Some(n) => fatx_cut(n, FATX_STEM - ".rebuilt".len()) + ".rebuilt",
        None => fatx_name(&name),
    };
    if short == name {
        return Ok(given.to_path_buf());
    }
    if short.is_empty() || short == ".rebuilt" {
        return Err(format!("nothing of the name {name} is left on FATX: give another"));
    }
    let out = given.with_file_name(format!("{short}.{}", if is_cci(given) { "cci" } else { "iso" }));
    // Not over a file the user did not name: "(Disc 1)" and "(Disc 2)" may end up the same.
    if out.exists() || part_name(&out, 1).exists() {
        return Err(format!("the name is too long for FATX, and its short form {} exists: give another", out.display()));
    }
    eprintln!("name changed to \"{short}\": FATX holds at most {FATX_NAME} characters and refuses some");
    Ok(out)
}

/// Neither the output nor a part of it may replace the input.
fn check_output(input: &Path, out: &Path, split: bool) -> Result<(), String> {
    let inputs: Vec<PathBuf> = input_files(input).iter().filter_map(|p| fs::canonicalize(p).ok()).collect();
    let mut parts = (1..=9).filter(|_| split).map(|n| part_name(out, n)).chain([out.to_path_buf()]);
    if parts.any(|p| fs::canonicalize(p).is_ok_and(|p| inputs.contains(&p))) {
        return Err("output is the input".into());
    }
    Ok(())
}

// ---------------------------------------------------------------- batch

/// The images below a directory (a split one by its first part), except in `skip`.
fn find_images(dir: &Path, skip: &Path, out: &mut Vec<PathBuf>) -> Result<(), String> {
    let err = |e: io::Error| format!("{}: {e}", dir.display());
    let (mut files, mut later) = (Vec::new(), HashSet::new());
    for ent in fs::read_dir(dir).map_err(err)? {
        let p = ent.map_err(err)?.path();
        let ext = p.extension().map(|e| e.to_ascii_lowercase());
        if p.is_dir() {
            if fs::canonicalize(&p).ok().as_deref() != Some(skip) {
                find_images(&p, skip, out)?;
            }
        } else if ext.is_some_and(|e| e == "iso" || e == "cci") {
            later.extend(input_files(&p).into_iter().skip(1));
            files.push(p);
        }
    }
    files.retain(|p| !later.contains(p));
    out.extend(files);
    Ok(())
}

/// The folder a game goes to: by first letter (l) and region (r), in the order given.
fn group_folder(by: &str, name: &str, img: &Image) -> Result<PathBuf, String> {
    let mut dir = PathBuf::new();
    for c in by.chars() {
        dir.push(match c {
            'l' => match name.chars().next() {
                Some(c) if c.is_alphabetic() => c.to_uppercase().to_string(),
                _ => "#".into(),
            },
            _ => certificate(img, &read_image(img)?.0).map_or("Unknown".into(), |c| region_name(c.region)),
        });
    }
    Ok(dir)
}

struct Batch<'a> {
    keep: Keep,
    make: Make,
    ext: &'a str,
    group: &'a str,
    folders: bool,
}

/// A name FATX can hold (42 characters, some not allowed), for image files up
/// to ".1.iso" longer: without the last "(...)"s, then cut.
fn fatx_name(name: &str) -> String {
    fatx_cut(name, FATX_STEM)
}

const FATX_NAME: usize = 42;
const FATX_STEM: usize = FATX_NAME - ".1.iso".len();

fn fatx_cut(name: &str, longest: usize) -> String {
    let mut n: String = name.chars().filter(|c| (' '..='~').contains(c) && !"\"*+,/:;<=>?\\|".contains(*c)).collect();
    while n.len() > longest && n.ends_with(')') {
        match n.rfind(" (") {
            Some(at) => n.truncate(at),
            None => break,
        }
    }
    n.truncate(longest);
    n.trim_end_matches([' ', '.']).to_string()
}

fn batch(input: &Path, output: &Path, b: &Batch) -> Result<(), String> {
    fs::create_dir_all(output).map_err(|e| format!("{}: {e}", output.display()))?;
    let skip = fs::canonicalize(output).map_err(|e| e.to_string())?;
    if fs::canonicalize(input).ok().as_ref() == Some(&skip) {
        return Err("the output directory is the input".into());
    }
    let mut images = Vec::new();
    find_images(input, &skip, &mut images)?;
    images.sort();
    let (mut made, mut skipped, mut failed) = (0, 0, Vec::new());
    let mut names = HashSet::new();
    for (k, path) in images.iter().enumerate() {
        eprintln!("[{}/{}] {}", k + 1, images.len(), path.display());
        let r = (|| {
            let img = Image::open(path)?;
            let stem = base_name(path);
            let mut name = stem.file_name().unwrap_or_default().to_string_lossy().to_string();
            if b.make.split {
                let short = fatx_name(&name);
                if short.is_empty() {
                    return Err("nothing left of its name on FATX: rename it".into());
                }
                if short != name {
                    eprintln!("named {short}, for FATX");
                }
                name = short;
            }
            let mut dir = if b.group.is_empty() {
                output.join(path.parent().and_then(|p| p.strip_prefix(input).ok()).unwrap_or(Path::new("")))
            } else {
                output.join(group_folder(b.group, &name, &img)?)
            };
            if b.folders {
                dir.push(&name);
            }
            let out = dir.join(format!("{name}.{}", b.ext));
            if !names.insert(out.clone()) {
                return Err(format!("another image went to {} already", out.display()));
            }
            if out.exists() || part_name(&out, 1).exists() {
                eprintln!("{} exists, skipped", out.display());
                return Ok(false);
            }
            fs::create_dir_all(&dir).map_err(|e| format!("{}: {e}", dir.display()))?;
            rebuild(&img, &out, b.keep, b.make).map(|_| true)
        })();
        match r {
            Ok(true) => made += 1,
            Ok(false) => skipped += 1,
            Err(e) => {
                eprintln!("xvbx: {e}");
                failed.push(path);
            }
        }
    }
    eprintln!("{made} made, {skipped} skipped, {} failed", failed.len());
    if failed.is_empty() {
        return Ok(());
    }
    Err(failed.iter().fold("these failed:".to_string(), |s, p| format!("{s}\n  {}", p.display())))
}

// ---------------------------------------------------------------- info

struct Certificate {
    id: u32,
    title: String,
    region: u32,
    version: u32,
}

/// What default.xbe says about the game (title.rs describes where).
fn certificate(img: &Image, tree: &[Node]) -> Option<Certificate> {
    let xbe = tree.iter().find(|n| n.name.eq_ignore_ascii_case(b"default.xbe"))?;
    let Kind::File { size, src: Src::Image(at) } = &xbe.kind else { return None };
    let read = |off: u64, len: usize| {
        let mut buf = vec![0u8; len];
        (off + len as u64 <= *size && img.read(&mut buf, at + off).is_ok()).then_some(buf)
    };
    let header = read(0, 0x11C)?;
    if &header[..4] != b"XBEH" {
        return None;
    }
    let cert = read(le32(&header, 0x118).checked_sub(le32(&header, 0x104))? as u64, 0xB0)?;
    let title: Vec<u16> = (0..40).map(|k| le16(&cert, 0xC + k * 2) as u16).take_while(|&c| c != 0).collect();
    Some(Certificate {
        id: le32(&cert, 8),
        title: String::from_utf16_lossy(&title).trim().to_string(),
        region: le32(&cert, 0xA0),
        version: le32(&cert, 0xAC),
    })
}

fn region_name(region: u32) -> String {
    let names: Vec<&str> = [(1, "USA"), (4, "PAL"), (2, "JPN")].iter().filter(|r| region & r.0 != 0).map(|r| r.1).collect();
    match names.len() {
        0 => "Unknown".into(),
        3 => "GLO".into(),
        _ => names.join("-"),
    }
}

/// Every file with its path and place in the tree.
fn all_files(tree: &[Node], dir: &str, out: &mut Vec<(String, u64, Src)>) {
    for n in tree {
        let path = format!("{dir}{}", String::from_utf8_lossy(&n.name));
        match &n.kind {
            Kind::Dir(c) => all_files(c, &format!("{path}/"), out),
            Kind::File { size, src } => out.push((path, *size, src.clone())),
        }
    }
}

fn info(path: &Path, list: bool) -> Result<(), String> {
    let img = Image::open(path)?;
    let (tree, used) = read_image(&img)?;
    match certificate(&img, &tree) {
        Some(c) => {
            println!("title     {}", c.title);
            println!("title id  {:08X}", c.id);
            println!("region    {}", region_name(c.region));
            println!("version   {:08X}", c.version);
        }
        None if is_360(Some(&img), &tree) => println!("title     not read (Xbox 360 game)"),
        None => println!("title     none (no default.xbe with a certificate)"),
    }
    let parts = input_files(path);
    let bytes: u64 = parts.iter().filter_map(|p| fs::metadata(p).ok()).map(|m| m.len()).sum();
    let kind = match img {
        Image::Cci { .. } => "CCI",
        _ if img.base() > 0 => "redump (with its video partition)",
        _ => "XISO",
    };
    println!("image     {kind}, {} MiB in {} file{}", bytes >> 20, parts.len(), if parts.len() == 1 { "" } else { "s" });
    let mut files = Vec::new();
    all_files(&tree, "", &mut files);
    let taken: u64 = scrubbed(&img, used, false).files.iter().map(|f| f.1).sum();
    println!("game      {} MiB, {} MiB of them used by {} files", img.size() >> 20, taken >> 20, files.len());
    if list {
        println!("\n    sector        bytes  file");
        let at = |src: &Src| if let Src::Image(at) = src { at / SECTOR } else { 0 };
        files.sort_by_key(|f| at(&f.2));
        for (path, size, src) in &files {
            println!("{:>10} {size:>12}  {path}", at(src));
        }
    }
    Ok(())
}

/// SHA-256 of the image as a drive would hold it: a split one joined, a CCI
/// decompressed. Read on all cores, hashed in order.
fn checksum(path: &Path, threads: usize) -> Result<(), String> {
    let img = Image::open(path)?;
    let total = img.whole_size();
    let chunks = total.div_ceil(BUF as u64);
    let read = |i: u64| -> io::Result<Vec<u8>> {
        let at = i * BUF as u64;
        let mut buf = vec![0u8; (total - at).min(BUF as u64) as usize];
        match &img {
            Image::Iso { parts, .. } => parts.read_at(&mut buf, at)?,
            Image::Cci { cci, .. } => cci.read_at(&mut buf, at)?,
        }
        Ok(buf)
    };
    let mut hash = sha256::Sha256::new();
    std::thread::scope(|s| -> Result<(), String> {
        // Reader t brings chunks t, t + threads, ... and stays up to two ahead.
        let readers: Vec<_> = (0..threads as u64)
            .map(|t| {
                let (send, receive) = std::sync::mpsc::sync_channel(1);
                let read = &read;
                s.spawn(move || {
                    for i in (t..chunks).step_by(threads) {
                        if send.send(read(i)).is_err() {
                            return;
                        }
                    }
                });
                receive
            })
            .collect();
        let (t0, mut shown) = (Instant::now(), Instant::now());
        for i in 0..chunks {
            let data = readers[i as usize % threads].recv().map_err(|_| "a reader stopped")?.map_err(|e| e.to_string())?;
            hash.update(&data);
            if shown.elapsed() >= Duration::from_millis(250) {
                shown = Instant::now();
                progress((i + 1) * BUF as u64, total, t0);
            }
        }
        Ok(())
    })?;
    eprintln!();
    println!("{}  {}", hash.finish(), path.display());
    Ok(())
}

// ---------------------------------------------------------------- compare

/// One side of a comparison: an image, or a directory of files.
struct Side {
    img: Option<Image>,
    files: BTreeMap<Vec<u8>, (String, u64, Src)>, // by path, upper case
}

impl Side {
    fn open(path: &Path) -> Result<Side, String> {
        let (img, tree) = if path.is_dir() {
            (None, scan_dir(path)?)
        } else {
            let img = Image::open(path)?;
            let tree = read_image(&img)?.0;
            (Some(img), tree)
        };
        let mut files = Vec::new();
        all_files(&tree, "", &mut files);
        Ok(Side { img, files: files.into_iter().map(|f| (key(f.0.as_bytes()), f)).collect() })
    }

    fn read(&self, src: &Src, buf: &mut [u8], off: u64) -> io::Result<()> {
        read_src(self.img.as_ref(), src, buf, off)
    }
}

/// Compares two images' files, wherever they lie in the image. True if the same.
fn compare(a: &Path, b: &Path, threads: usize) -> Result<bool, String> {
    let (one, two) = (Side::open(a)?, Side::open(b)?);
    let mut different = std::collections::BTreeSet::new();
    let mut work: Vec<(&(String, u64, Src), &Src, u64, u64)> = Vec::new(); // file, the other's source, offset, length
    for (k, f) in &one.files {
        match two.files.get(k) {
            None => {
                different.insert(format!("only in {}: {}", a.display(), f.0));
            }
            Some(g) if g.1 != f.1 => {
                different.insert(format!("different size: {} ({} and {} bytes)", f.0, f.1, g.1));
            }
            Some(g) => work.extend((0..f.1.div_ceil(PIECE)).map(|i| (f, &g.2, i * PIECE, PIECE.min(f.1 - i * PIECE)))),
        }
    }
    for (_, f) in two.files.iter().filter(|(k, _)| !one.files.contains_key(*k)) {
        different.insert(format!("only in {}: {}", b.display(), f.0));
    }
    let different = std::sync::Mutex::new(different);
    let sizes: Vec<u64> = work.iter().map(|w| w.3).collect();
    run_all(&sizes, threads, &|| {
        let (mut x, mut y) = (vec![0u8; PIECE as usize], vec![0u8; PIECE as usize]);
        let (work, different, one, two) = (&work, &different, &one, &two);
        Box::new(move |i| {
            let (f, other, off, len) = work[i];
            let (x, y) = (&mut x[..len as usize], &mut y[..len as usize]);
            one.read(&f.2, x, off)?;
            two.read(other, y, off)?;
            if x != y {
                different.lock().unwrap().insert(format!("different: {}", f.0));
            }
            Ok(())
        })
    })?;
    let different = different.into_inner().unwrap();
    for d in &different {
        println!("{d}");
    }
    if different.is_empty() {
        println!("the same {} files", one.files.len());
    }
    Ok(different.is_empty())
}

// ---------------------------------------------------------------- main

fn usage() -> ! {
    eprintln!(
        "usage: xvbx x <image> [dir]             extract (default dir: image name)\n\
         \x20      xvbx c [-s] [-m] <dir> [out]     build an image from a directory\n\
         \x20      xvbx r [-s] [-m] [-a|-z|-t] <image> [out]\n\
         \x20                                       rebuild an image, files packed tightly\n\
         \x20      xvbx b [-s] [-m] [-a|-z|-t] [-c] [-f] [-g l|r|lr|rl] <dir> <out dir>\n\
         \x20                                       rebuild every image in a directory\n\
         \x20      xvbx d <a> <b>                   compare the files of two images (or directories)\n\
         \x20      xvbx i [-l] <image>              title and sizes (-l: list the files)\n\
         \x20      xvbx h <image>                   SHA-256 (split: joined, CCI: decompressed)\n\
         <image>: XISO, redump image (Xbox or Xbox 360) or CCI (a split set: its name.1.iso or name.1.cci).\n\
         [out] ending in .cci is written as CCI, otherwise XISO (default: <name>.iso).\n\
         \x20 -s  split into parts below 4 GiB (FATX): name.1.iso, name.2.iso, ...\n\
         \x20 -a  no repacking: copy the game partition as is, every sector\n\
         \x20 -z  scrub: as -a, with the sectors no file uses zeroed\n\
         \x20 -t  scrub and trim: as -z, and cut after the last used sector\n\
         \x20 -m  a mounter too: a default.xbe that starts the image from the Xbox's disk\n\
         \x20     (Cerbios), and the game's TitleImage.xbx. Implies -s, for b also -f\n\
         \x20 -c  b: make CCIs, not XISOs\n\
         \x20 -f  b: a folder for each game\n\
         \x20 -g  b: folders by first letter (l), region (r) or both\n\
         \x20 -j n  threads (default: all cores)"
    );
    exit(2);
}

/// "game.1.cci" -> "game", "game.1.iso" -> "game", "game.iso" -> "game"
fn base_name(p: &Path) -> PathBuf {
    let s = p.to_string_lossy();
    let l = s.to_ascii_lowercase();
    // Not the ".1" of "Game v1.1.iso", unless a split set starts there.
    let set = input_files(p).len() > 1 || !p.exists();
    for ext in [".1.cci", ".cci", ".1.iso", ".iso", ".xiso"] {
        if l.ends_with(ext) && (set || ext != ".1.iso") {
            return PathBuf::from(&s[..s.len() - ext.len()]);
        }
    }
    p.to_path_buf()
}

fn main() {
    let mut args = std::env::args().skip(1);
    let cmd = args.next().unwrap_or_else(|| usage());
    let (mut split, mut keep, mut threads, mut paths) = (false, Keep::Files, 0usize, Vec::new());
    let (mut cci, mut folders, mut list, mut mounter, mut group) = (false, false, false, false, String::new());
    while let Some(a) = args.next() {
        // Options a command has no use for are refused, not ignored.
        let for_cmd = |cmds: &str| if !cmds.contains(cmd.as_str()) { usage() };
        match a.as_str() {
            "-s" => (split, _) = (true, for_cmd("crb")),
            "-m" => (mounter, split, folders, _) = (true, true, true, for_cmd("crb")),
            "-a" => (keep, _) = (Keep::All, for_cmd("rb")),
            "-z" => (keep, _) = (Keep::Scrub, for_cmd("rb")),
            "-t" => (keep, _) = (Keep::Trimmed, for_cmd("rb")),
            "-c" => (cci, _) = (true, for_cmd("b")),
            "-f" => (folders, _) = (true, for_cmd("b")),
            "-l" => (list, _) = (true, for_cmd("i")),
            "-g" => {
                for_cmd("b");
                group = args.next().filter(|g| ["l", "r", "lr", "rl"].contains(&g.as_str())).unwrap_or_else(|| usage());
            }
            "-j" => threads = args.next().and_then(|n| n.parse().ok()).filter(|&n| n > 0).unwrap_or_else(|| usage()),
            _ if a.starts_with('-') => usage(),
            _ => paths.push(PathBuf::from(a)),
        }
    }
    let wanted = match cmd.as_str() {
        "x" | "c" | "r" => 1..=2,
        "b" | "d" => 2..=2,
        "i" | "h" => 1..=1,
        _ => usage(),
    };
    if !wanted.contains(&paths.len()) {
        usage();
    }
    if threads == 0 {
        threads = std::thread::available_parallelism().map_or(1, |n| n.get());
    }
    let make = Make { split, mounter, threads };
    let input = &paths[0];
    let t0 = Instant::now();
    let r = match cmd.as_str() {
        "x" => (|| {
            let img = Image::open(input)?;
            let out = paths.get(1).cloned().unwrap_or_else(|| base_name(input));
            if out.exists() && fs::read_dir(&out).map_or(true, |mut d| d.next().is_some()) {
                return Err(format!("{}: exists and is not an empty directory", out.display()));
            }
            extract(&img, &read_image(&img)?.0, &out, threads)
        })(),
        "b" => batch(input, &paths[1], &Batch { keep, make, ext: if cci { "cci" } else { "iso" }, group: &group, folders }),
        "i" => info(input, list),
        "h" => checksum(input, threads),
        "d" => match compare(input, &paths[1], threads) {
            Ok(false) => exit(1),
            r => r.map(|_| ()),
        },
        _ => (|| {
            let out = paths.get(1).cloned().unwrap_or_else(|| {
                let b = base_name(input.to_string_lossy().trim_end_matches(std::path::is_separator).as_ref());
                PathBuf::from(format!("{}{}.iso", b.display(), if cmd == "r" { ".rebuilt" } else { "" }))
            });
            let out = if split { fatx_output(&out)? } else { out };
            check_output(input, &out, split)?;
            if let Some(dir) = out.parent() {
                fs::create_dir_all(dir).map_err(|e| format!("{}: {e}", dir.display()))?;
            }
            if cmd == "c" {
                create(input, &out, make)
            } else {
                rebuild(&Image::open(input)?, &out, keep, make)
            }
        })(),
    };
    if let Err(e) = r {
        fail(e);
    }
    if cmd != "i" {
        eprintln!("done in {:.1} s", t0.elapsed().as_secs_f64());
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fatx_names() {
        assert_eq!(fatx_name("Halo - Combat Evolved (USA)"), "Halo - Combat Evolved (USA)");
        assert_eq!(fatx_name("Need for Speed - Underground 2 (USA) (En,Fr,De)"), "Need for Speed - Underground 2 (USA)");
        assert_eq!(fatx_name("What? Me+You: Pok\u{e9}mon"), "What MeYou Pokmon");
        assert_eq!(fatx_name(&"x".repeat(60)).len(), 36);
    }

    #[test]
    fn output_names_for_fatx() {
        let out = |p: &str| fatx_output(Path::new(p));
        assert_eq!(out("no/Broken Sword - The Sleeping Dragon (USA).iso").unwrap(), Path::new("no/Broken Sword - The Sleeping Dragon.iso"));
        assert_eq!(out("no/Broken Sword - The Sleeping Dragon (USA).cci").unwrap(), Path::new("no/Broken Sword - The Sleeping Dragon.cci"));
        assert_eq!(out("no/Halo (USA).rebuilt.iso").unwrap(), Path::new("no/Halo (USA).rebuilt.iso"));
        assert_eq!(out("no/Panzer Dragoon Orta (USA) (En,Ja).rebuilt.iso").unwrap(), Path::new("no/Panzer Dragoon Orta (USA).rebuilt.iso"));
        assert!(out("no/???.iso").is_err());
    }

    /// An XGD3 redump image (sparse) with one file: the game partition is
    /// found, ends where the video partition goes on, and gets no mounter.
    #[test]
    fn a_360_image() {
        let dir = std::env::temp_dir().join(format!("xvbx-360-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let (path, base) = (dir.join("game.iso"), 0x0208_0000);
        let f = File::create(&path).unwrap();
        let mut volume = MAGIC.to_vec();
        volume.extend(34u32.to_le_bytes());
        volume.extend(2048u32.to_le_bytes());
        f.write_all_at(&volume, base + VOLUME_SECTOR * SECTOR).unwrap();
        f.write_all_at(&dir_table(&[b"default.xex"], &[(35, 4, 0x20)]), base + 34 * SECTOR).unwrap();
        f.write_all_at(b"XEX2", base + 35 * SECTOR).unwrap();
        for (len, size) in [(40 * SECTOR, 40 * SECTOR), (0x2_0451_0000 + 99 * SECTOR, 0x2_0451_0000)] {
            if len > 1 << 30 && cfg!(windows) {
                continue; // not sparse there
            }
            f.set_len(base + len).unwrap();
            let img = Image::open(&path).unwrap();
            assert_eq!((img.base(), img.size(), img.whole_size()), (base, size, base + len));
        }
        f.set_len(base + 40 * SECTOR).unwrap();
        let img = Image::open(&path).unwrap();
        let make = Make { split: true, mounter: true, threads: 1 };
        assert!(rebuild(&img, &dir.join("out.iso"), Keep::Trimmed, make).unwrap_err().contains("360"));
        rebuild(&img, &dir.join("out.iso"), Keep::Trimmed, Make { mounter: false, ..make }).unwrap();
        // without the video partition it is known by its default.xex
        let out = Image::open(&dir.join("out.iso")).unwrap();
        assert_eq!((out.base(), out.size()), (0, 36 * SECTOR));
        assert!(is_360(Some(&out), &read_image(&out).unwrap().0));
        assert!(compare(&path, &dir.join("out.iso"), 1).unwrap());
        drop((f, img, out));
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn ranges_are_cut_at_parts() {
        assert_eq!(cut(5, 20, 10), [(0, 5, 0, 5), (1, 0, 5, 10), (2, 0, 15, 5)]);
        assert_eq!(cut(10, 3, 10), [(1, 0, 0, 3)]);
    }
}
