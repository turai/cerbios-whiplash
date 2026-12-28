// SPDX-License-Identifier: GPL-3.0-or-later
//! xvblade: read-only disk server that exports every ISO in a directory as its
//! own AoE (ATA over Ethernet) device, with the AoE messages in UDP datagrams. Split images (name.1.iso,
//! name.2.iso, ...) are one device. CCI images (name.cci, or split as
//! name.1.cci, name.2.cci, ...) are exported too, decompressed as they are
//! read, so the client sees the XISO they hold. The ISO file name is the device's AoE
//! config string, so a client can list images with one broadcast config query.
//!
//! Usage: xvblade -d <iso dir> [-p <udp port>] [-s <first shelf>] [-v] [-t]
//! (-v logs every request, -t prints throughput statistics every 10 seconds)
//!
//! A datagram holds one AoE message, from the AoE header on (what follows the
//! Ethernet header in an AoE frame).
//!
//! Addressing: image n is shelf `first + n / 255`, slot `n % 255`. At start
//! the images are numbered in name order. The directory is rescanned when its
//! mtime changes (checked on each config query); an image keeps its number for
//! as long as the server runs: a new file gets the next number, a removed one
//! leaves its number unused. Otherwise a file copied in mid-game would shift
//! the running game's address onto another image.

mod cache;
mod cci;
#[allow(dead_code)] // the compressor is xvbx's
mod lz4;
mod parts;
mod stats;
mod sys;
mod title;

use std::collections::HashMap;
use std::fs::{self, File};
use std::io;
use std::net::{Ipv4Addr, SocketAddr, SocketAddrV4, UdpSocket};
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Sender};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant, SystemTime};

/// A read repeated (same client, same tag) within this long of the first is
/// left unanswered: the answer to the first is on its way. Over a wifi
/// bridge a request is now and then held until the client's resend follows it,
/// and both arrive together; answering both only takes airtime from the
/// stream. A resend after a lost answer comes later (netiso: 25 ms at least,
/// doubling) and is answered.
const REPEAT_WINDOW: Duration = Duration::from_millis(20);

/// The UDP port, unless -p says otherwise. Below the ports systems hand out to
/// clients (32768 and up).
const UDP_PORT: u16 = 28842;

// AoE header
const H_VERFL: usize = 0;
const H_ERR: usize = 1;
const H_MAJOR: usize = 2;
const H_MINOR: usize = 4;
const H_CMD: usize = 5;
const H_TAG: usize = 6;
const HDR: usize = 10;
// ATA args
const A_AFLAGS: usize = 10;
const A_ERRFEAT: usize = 11;
const A_COUNT: usize = 12;
const A_CMDSTAT: usize = 13;
const A_LBA: usize = 14;
const ATA_HDR: usize = 22;
// config args
const C_BUFCNT: usize = 10;
const C_FWVER: usize = 12;
const C_SECTORS: usize = 14;
const C_VERCMD: usize = 15;
const C_LEN: usize = 16;
const CFG_HDR: usize = 18;

const FL_RESP: u8 = 0x08;
const FL_ERR: u8 = 0x04;
const AF_EXT: u8 = 0x40;
const AF_WRITE: u8 = 0x01;

/// Sectors in one answer: what fits a full Ethernet frame. (1500 - 28 bytes of
/// IP and UDP headers - 22 of AoE and ATA headers.)
const MAX_SECTORS: usize = 2;

// A read by bytes (command 0xF0, AoE's vendor range), for more in a
// datagram than the two whole sectors that fit. The answer has the
// data after the same first 4 bytes.
const CMD_READ: u8 = 0xF0;
const R_ERROR: usize = 10; // in the answer: 0, or 1 when the bytes could not be read
const R_LENGTH: usize = 12;
const R_DATA: usize = 14; // in the answer
const R_OFFSET: usize = 14; // in the request, 8 bytes, big-endian as all of AoE
const READ_HDR: usize = 22;
/// The most the Xbox's own network stack takes in a packet; its NIC loses
/// frames that are filled to the end.
const MAX_READ: usize = 1304;
/// The config reply's "firmware version": from 2 on, CMD_READ is there.
const VERSION: u16 = 2;

const ERR_BADCMD: u8 = 1;
const ERR_BADARG: u8 = 2;
const ERR_CFGSET: u8 = 4;

// Requests a client may have outstanding. Requests are served one at a time; the
// socket queues the rest. 16 limited an Xbox to ~4.8 MB/s at a 3 ms round trip.
const BUFFERS: u16 = 64;

struct Target {
    id: u64, // cache key; kept while the same files are exported
    name: String,
    files: Vec<(PathBuf, Version)>, // one, or a split image's parts in order
    cci: bool,
    sectors: u64, // 512-byte; 0 while a CCI is incomplete
    source: Option<Arc<cache::Source>>,
    title: Arc<OnceLock<Option<title::Title>>>, // set by a title reader; unset until then
}

/// Threads that read the images' titles (default.xbe), so a slow disk delays
/// no reply: until an image's title is read, its config reply has the file
/// name alone.
const TITLE_READERS: usize = 4;

struct TitleJob {
    name: String,
    files: Vec<PathBuf>,
    cci: bool,
    size: u64,
    title: Arc<OnceLock<Option<title::Title>>>,
}

fn start_title_readers(verbose: bool) -> Sender<TitleJob> {
    let (send, receive) = mpsc::channel::<TitleJob>();
    let receive = Arc::new(Mutex::new(receive));
    for _ in 0..TITLE_READERS {
        let receive = receive.clone();
        std::thread::spawn(move || loop {
            let job = match receive.lock().unwrap().recv() {
                Ok(job) => job,
                Err(_) => return,
            };
            let found = open_files(&job.name, &job.files, job.cci).and_then(|source| title::read_title(&source, job.size));
            if verbose {
                match &found {
                    Some(t) => eprintln!("  {}: {} ({:08X})", job.name, t.name, t.id),
                    None => eprintln!("  {}: no title", job.name),
                }
            }
            let _ = job.title.set(found);
        });
    }
    send
}

/// An image found in the directory: an ISO, a CCI, or a split one's parts.
struct Found {
    name: String,
    files: Vec<(PathBuf, Version)>,
    cci: bool,
}

/// Groups the directory's files into images. name.1.cci, name.2.cci, ... are
/// one image, name.cci, if the numbers run from 1 without a gap (otherwise it
/// is listed with no sectors until the missing part arrives). name.1.iso,
/// name.2.iso, ... are one image, name.iso; but a number may be a version
/// ("Game v1.1.iso"), so files that do not make a split image stay themselves.
fn group_images(files: Vec<(String, PathBuf, Version)>) -> Vec<Found> {
    let mut found = vec![];
    let mut split: HashMap<String, Vec<(u32, PathBuf, Version)>> = HashMap::new();
    let mut split_iso: HashMap<String, Vec<(u32, Found)>> = HashMap::new();
    for (name, path, version) in files {
        let lower = name.to_ascii_lowercase();
        if lower.ends_with(".iso") {
            let part = name[..name.len() - 4].rsplit_once('.').and_then(|(base, n)| Some((format!("{base}.iso"), n.parse::<u32>().ok()?)));
            let file = Found { name, files: vec![(path, version)], cci: false };
            match part {
                Some((base, n)) => split_iso.entry(base).or_default().push((n, file)),
                None => found.push(file),
            }
        } else if let Some(stem) = lower.strip_suffix(".cci").map(|_| &name[..name.len() - 4]) {
            match stem.rsplit_once('.').and_then(|(base, n)| Some((base, n.parse::<u32>().ok()?))) {
                Some((base, n)) => split.entry(format!("{base}.cci")).or_default().push((n, path, version)),
                None => found.push(Found { name, files: vec![(path, version)], cci: true }),
            }
        }
    }
    for (name, mut parts) in split_iso {
        parts.sort_by_key(|p| p.0);
        let numbered = parts.len() > 1 && parts.iter().enumerate().all(|(k, p)| p.0 as usize == k + 1);
        if !numbered || !parts::continues(parts[1..].iter().map(|p| p.1.files[0].0.as_path())) {
            found.extend(parts.into_iter().map(|p| p.1));
        } else if !found.iter().any(|f| f.name == name) {
            found.push(Found { name, files: parts.into_iter().flat_map(|p| p.1.files).collect(), cci: false });
        }
    }
    for (name, mut parts) in split {
        if found.iter().any(|f| f.name == name) {
            continue; // name.cci itself is there too: it wins
        }
        parts.sort_by_key(|p| p.0);
        let files = parts.into_iter().map(|(_, p, v)| (p, v)).collect();
        found.push(Found { name, files, cci: true });
    }
    found.sort_by(|a, b| a.name.cmp(&b.name));
    found
}

/// An image's size in 512-byte sectors; 0 for a CCI that is not whole yet.
fn image_sectors(f: &Found) -> u64 {
    if !f.cci {
        return f.files.iter().map(|(_, v)| v.len).sum::<u64>() / 512;
    }
    let numbered_from_1 = f.files.len() == 1 && f.name.eq_ignore_ascii_case(&f.files[0].0.file_name().unwrap_or_default().to_string_lossy())
        || f.files.iter().enumerate().all(|(k, (p, _))| {
            let n = p.file_name().unwrap_or_default().to_string_lossy().to_string();
            n.len() > 4 && n[..n.len() - 4].rsplit_once('.').is_some_and(|(_, d)| d.parse::<usize>() == Ok(k + 1))
        });
    if !numbered_from_1 {
        return 0;
    }
    let mut sectors = 0;
    for (path, _) in &f.files {
        match File::open(path).and_then(|file| cci::part_sectors(&file)) {
            Ok(s) => sectors += s,
            Err(_) => return 0,
        }
    }
    sectors * (cci::SECTOR / 512)
}

fn open_source(t: &Target) -> Option<cache::Source> {
    let paths: Vec<PathBuf> = t.files.iter().map(|(p, _)| p.clone()).collect();
    open_files(&t.name, &paths, t.cci)
}

fn open_files(name: &str, paths: &[PathBuf], cci: bool) -> Option<cache::Source> {
    let opened = if cci { cci::Cci::open(paths).map(cache::Source::Cci) } else { parts::Parts::open(paths).map(cache::Source::Iso) };
    opened.map_err(|e| eprintln!("xvblade: {name}: {e}")).ok()
}

/// Which file a path holds right now. All redump images have the same size,
/// so a file deleted and copied in again (or rewritten in place) is told apart
/// by its inode (Windows: creation time) and modification time; then its open handle and cached chunks
/// are dropped instead of serving the old file.
#[derive(Clone, Copy, PartialEq, Eq)]
struct Version {
    len: u64,
    stamp: sys::Stamp,
}

fn version_of(path: &Path) -> Option<Version> {
    let m = fs::metadata(path).ok()?; // follows symlinks
    m.is_file().then(|| Version { len: m.len(), stamp: sys::stamp(&m) })
}

struct Server {
    socket: Arc<UdpSocket>,
    dir: PathBuf,
    shelf: u16,
    verbose: bool,
    targets: Vec<Option<Target>>, // index = address; None: removed while running
    dir_mtime: Option<SystemTime>,
    last_scan: Option<Instant>,
    cache: cache::Cache,
    next_id: u64,
    stats: Option<stats::Stats>,
    recent_reads: HashMap<(SocketAddrV4, u32), Instant>, // first arrival of recent reads by (client, tag)
    last_purge: Instant,
    title_jobs: Sender<TitleJob>,
}

fn die(msg: &str, e: io::Error) -> ! {
    eprintln!("xvblade: {msg}: {e}");
    std::process::exit(1)
}

fn be16(b: &[u8], o: usize) -> u16 {
    u16::from_be_bytes([b[o], b[o + 1]])
}

/// Copy `s` into an ATA identify string field (byte-swapped per word, space padded).
fn ata_str(id: &mut [u8], word: usize, words: usize, s: &str) {
    let mut b = vec![b' '; words * 2];
    for (i, c) in s.bytes().filter(|c| c.is_ascii_graphic() || *c == b' ').take(words * 2).enumerate() {
        b[i] = c;
    }
    for i in 0..words {
        id[(word + i) * 2] = b[i * 2 + 1];
        id[(word + i) * 2 + 1] = b[i * 2];
    }
}

// Replies are built and sent from the network thread and from the cache's
// reader threads (sending on a socket is thread-safe).

fn reply_header(req: &[u8], major: u16, minor: u8, len: usize) -> Vec<u8> {
    let mut r = vec![0u8; len];
    r[H_VERFL] = 0x10 | FL_RESP;
    r[H_MAJOR..H_MAJOR + 2].copy_from_slice(&major.to_be_bytes());
    r[H_MINOR] = minor;
    r[H_CMD] = req[H_CMD];
    r[H_TAG..H_TAG + 4].copy_from_slice(&req[H_TAG..H_TAG + 4]);
    r
}

/// The number a client puts in a request, to know its answer by.
fn tag_of(req: &[u8]) -> u32 {
    u32::from_be_bytes(req[H_TAG..H_TAG + 4].try_into().expect("4 bytes"))
}

fn transmit(socket: &UdpSocket, client: SocketAddrV4, verbose: bool, r: Vec<u8>) {
    if let Err(e) = socket.send_to(&r, client) {
        if verbose {
            eprintln!("xvblade: send to {client}: {e}");
        }
    }
}

/// The bytes a request asks for, if it is a read.
fn read_length(req: &[u8]) -> Option<usize> {
    match req[H_CMD] {
        0 if req.len() >= ATA_HDR && matches!(req[A_CMDSTAT], 0x20 | 0x24) => Some(req[A_COUNT] as usize * 512),
        CMD_READ if req.len() >= READ_HDR => Some(be16(req, R_LENGTH) as usize),
        _ => None,
    }
}

/// Answers can be larger than requests, so with the port open to the internet
/// a forged source address would aim them at a stranger: only local networks
/// are answered.
fn is_local(ip: &Ipv4Addr) -> bool {
    ip.is_private() || ip.is_link_local() || ip.is_loopback()
}

#[allow(clippy::too_many_arguments)]
fn ata_reply(socket: &UdpSocket, client: SocketAddrV4, verbose: bool, req: &[u8], major: u16, minor: u8, status: u8, error: u8, data: &[u8]) {
    if verbose {
        let lba = req[A_LBA..A_LBA + 6].iter().rev().fold(0u64, |a, &b| a << 8 | b as u64);
        eprintln!("ata {major}.{minor} cmd {:02x} lba {lba} cnt {} -> {status:02x}/{error:02x}", req[A_CMDSTAT], req[A_COUNT]);
    }
    let mut r = reply_header(req, major, minor, ATA_HDR + data.len());
    r[A_AFLAGS] = req[A_AFLAGS];
    r[A_ERRFEAT] = error;
    r[A_COUNT] = req[A_COUNT];
    r[A_CMDSTAT] = status;
    r[A_LBA..A_LBA + 6].copy_from_slice(&req[A_LBA..A_LBA + 6]);
    r[ATA_HDR..].copy_from_slice(data);
    transmit(socket, client, verbose, r);
}

/// The answer to a read of either kind: its data, or an error if the image
/// could not be read.
fn data_reply(socket: &UdpSocket, client: SocketAddrV4, verbose: bool, req: &[u8], major: u16, minor: u8, data: Option<&[u8]>) {
    if req[H_CMD] == CMD_READ {
        if verbose {
            let offset = u64::from_be_bytes(req[R_OFFSET..R_OFFSET + 8].try_into().expect("8 bytes"));
            eprintln!("read {major}.{minor} at {offset}: {:?} bytes", data.map(<[u8]>::len));
        }
        let bytes = data.unwrap_or(&[]);
        let mut r = reply_header(req, major, minor, R_DATA + bytes.len());
        r[R_ERROR] = data.is_none() as u8;
        r[R_LENGTH..R_LENGTH + 2].copy_from_slice(&(bytes.len() as u16).to_be_bytes());
        r[R_DATA..].copy_from_slice(bytes);
        return transmit(socket, client, verbose, r);
    }
    match data {
        Some(bytes) => ata_reply(socket, client, verbose, req, major, minor, 0x40, 0, bytes),
        None => ata_reply(socket, client, verbose, req, major, minor, 0x41, 0x40, &[]), // UNC
    }
}

/// The page a list query asks for in its string, "\0<first, 4 hex><count, 4 hex>":
/// hundreds of answers at once are more than the console's network chip can hold.
/// (A server without pages ignores the string, and answers with every image.)
fn page(query: &[u8]) -> Option<(usize, usize)> {
    let digits = std::str::from_utf8(query.strip_prefix(b"\0")?).ok()?;
    if digits.len() != 8 || !digits.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    let number = |s| usize::from_str_radix(s, 16).ok();
    Some((number(&digits[..4])?, number(&digits[4..])?))
}

impl Server {
    fn open(socket: UdpSocket, dir: PathBuf, shelf: u16, verbose: bool, stats: bool) -> Server {
        let socket = Arc::new(socket);
        let answers = socket.clone();
        let mut s = Server {
            stats: stats.then(|| stats::Stats::new()),
            socket,
            dir,
            shelf,
            verbose,
            targets: vec![],
            dir_mtime: None,
            last_scan: None,
            cache: cache::Cache::new(Arc::new(move |w: &cache::Waiter, data: Option<&[u8]>| {
                data_reply(&answers, w.client, verbose, &w.request, w.major, w.minor, data)
            })),
            next_id: 0,
            recent_reads: HashMap::new(),
            last_purge: Instant::now(),
            title_jobs: start_title_readers(verbose),
        };
        s.rescan(true);
        eprintln!("xvblade: {} images in {}", s.targets.iter().flatten().count(), s.dir.display());
        s
    }

    /// Queues the image for a title reader (not one still incomplete).
    fn read_title_later(jobs: &Sender<TitleJob>, found: &Found, sectors: u64) -> Arc<OnceLock<Option<title::Title>>> {
        let title = Arc::new(OnceLock::new());
        if sectors > 0 {
            let files = found.files.iter().map(|(p, _)| p.clone()).collect();
            let _ = jobs.send(TitleJob { name: found.name.clone(), files, cci: found.cci, size: sectors * 512, title: title.clone() });
        }
        title
    }

    fn rescan(&mut self, force: bool) {
        if !force {
            if let Some(t) = self.last_scan {
                if t.elapsed().as_millis() < 1000 {
                    return;
                }
            }
        }
        self.last_scan = Some(Instant::now());
        let mtime = fs::metadata(&self.dir).and_then(|m| m.modified()).ok();
        // A file still being copied in grows without touching the directory's
        // mtime, so known images' sizes are checked too.
        // A file still being copied in, or rewritten in place, changes without
        // touching the directory's mtime, so known images are checked too.
        let changed = self.targets.iter().flatten().any(|t| t.files.iter().any(|(p, v)| version_of(p) != Some(*v)));
        if !force && mtime == self.dir_mtime && !changed {
            return;
        }
        self.dir_mtime = mtime;
        let list: Vec<(String, PathBuf, Version)> = match fs::read_dir(&self.dir) {
            Ok(rd) => rd
                .filter_map(|e| e.ok())
                .filter_map(|e| {
                    let name = e.file_name().into_string().ok()?;
                    let lower = name.to_ascii_lowercase();
                    if !(lower.ends_with(".iso") || lower.ends_with(".cci")) || name.len() > 1024 {
                        return None;
                    }
                    let version = version_of(&e.path())?;
                    Some((name, e.path(), version))
                })
                .collect(),
            Err(e) => {
                eprintln!("xvblade: {}: {e}", self.dir.display());
                vec![]
            }
        };
        let list = group_images(list);
        // An image still there keeps its slot; a different file under the same
        // name (copied again, or still being copied in) keeps the slot but is
        // opened again and gets a new cache id.
        let mut slots: Vec<Option<Target>> = std::mem::take(&mut self.targets);
        let mut seen = vec![false; slots.len()];
        let mut added = vec![];
        for found in list {
            match slots.iter().position(|s| s.as_ref().is_some_and(|t| t.name == found.name)) {
                Some(k) => {
                    seen[k] = true;
                    let t = slots[k].as_mut().unwrap();
                    if t.files != found.files {
                        self.cache.forget(t.id);
                        self.next_id += 1;
                        let sectors = image_sectors(&found);
                        let title = Self::read_title_later(&self.title_jobs, &found, sectors);
                        *t = Target { id: self.next_id, name: found.name, files: found.files, cci: found.cci, sectors, source: None, title };
                    }
                }
                None => added.push(found),
            }
        }
        for (k, slot) in slots.iter_mut().enumerate() {
            if !seen[k] {
                if let Some(gone) = slot.take() {
                    self.cache.forget(gone.id);
                }
            }
        }
        for found in added {
            self.next_id += 1;
            let sectors = image_sectors(&found);
            let title = Self::read_title_later(&self.title_jobs, &found, sectors);
            slots.push(Some(Target { id: self.next_id, name: found.name, files: found.files, cci: found.cci, sectors, source: None, title }));
        }
        self.targets = slots;
        if self.verbose {
            for (i, t) in self.targets.iter().enumerate() {
                let Some(t) = t else { continue };
                let (ma, mi) = self.addr(i);
                eprintln!("  e{ma}.{mi} {} ({} sectors)", t.name, t.sectors);
            }
        }
    }

    fn addr(&self, i: usize) -> (u16, u8) {
        (self.shelf + (i / 255) as u16, (i % 255) as u8)
    }

    /// Indices of targets matching the (possibly wildcard) shelf/slot.
    fn matching(&self, major: u16, minor: u8) -> Vec<usize> {
        (0..self.targets.len())
            .filter(|&i| self.targets[i].is_some())
            .filter(|&i| {
                let (ma, mi) = self.addr(i);
                (major == 0xFFFF || major == ma) && (minor == 0xFF || minor == mi)
            })
            .collect()
    }

    fn run(&mut self) -> ! {
        let mut buf = vec![0u8; 65536];
        loop {
            let before = Instant::now();
            let received = self.socket.recv_from(&mut buf);
            let arrived = Instant::now();
            let (n, client) = match received {
                Ok((n, SocketAddr::V4(client))) => (n, client),
                Ok(_) => continue,
                // ConnectionReset: on Windows, an earlier answer found its client gone.
                Err(e) if matches!(e.kind(), io::ErrorKind::Interrupted | io::ErrorKind::ConnectionReset) => continue,
                Err(e) => die("receive", e),
            };
            if n < HDR || buf[H_VERFL] & FL_RESP != 0 || !is_local(client.ip()) {
                continue;
            }
            let req = buf[..n].to_vec();
            if req[H_VERFL] >> 4 != 1 {
                continue;
            }
            self.serve(client, &req, arrived, arrived - before);
        }
    }

    fn serve(&mut self, client: SocketAddrV4, req: &[u8], arrived: Instant, waited: Duration) {
        let started = Instant::now();
        match req[H_CMD] {
            0 | CMD_READ => {
                if self.quick_repeat(client, req, arrived) {
                    if let Some(stats) = &mut self.stats {
                        stats.repeat_skipped();
                    }
                } else if req[H_CMD] == CMD_READ {
                    self.read(client, req);
                } else {
                    self.ata(client, req);
                }
            }
            1 => self.config(client, req),
            _ => {
                for i in self.matching(be16(req, H_MAJOR), req[H_MINOR]) {
                    self.reply_err(client, req, i, ERR_BADCMD);
                }
            }
        }
        if let Some(stats) = &mut self.stats {
            let bytes = read_length(req);
            if bytes.is_some() {
                stats.read_arrived(client, tag_of(req), arrived);
            }
            stats.record(waited, started.elapsed(), bytes.unwrap_or(0) as u64);
            stats.report_if_due(&self.cache);
        }
    }

    /// A read whose first copy (same client, same tag) arrived less than
    /// REPEAT_WINDOW ago.
    fn quick_repeat(&mut self, client: SocketAddrV4, req: &[u8], arrived: Instant) -> bool {
        if read_length(req).is_none() {
            return false;
        }
        if self.last_purge.elapsed() > Duration::from_secs(1) {
            self.recent_reads.retain(|_, first| first.elapsed() < Duration::from_secs(1));
            self.last_purge = Instant::now();
        }
        let key = (client, tag_of(req));
        match self.recent_reads.get(&key) {
            Some(first) if arrived.duration_since(*first) < REPEAT_WINDOW => true,
            _ => {
                self.recent_reads.insert(key, arrived);
                false
            }
        }
    }

    fn header(&self, req: &[u8], i: usize, len: usize) -> Vec<u8> {
        let (ma, mi) = self.addr(i);
        reply_header(req, ma, mi, len)
    }

    fn xmit(&self, client: SocketAddrV4, r: Vec<u8>) {
        transmit(&self.socket, client, self.verbose, r)
    }

    fn reply_err(&self, client: SocketAddrV4, req: &[u8], i: usize, err: u8) {
        let mut r = self.header(req, i, HDR);
        r[H_VERFL] |= FL_ERR;
        r[H_ERR] = err;
        self.xmit(client, r);
    }

    /// Answers a query for images. One that asks for a page (see `page`) gets
    /// only those images, each with its place and how many there are.
    fn config(&mut self, client: SocketAddrV4, req: &[u8]) {
        if req.len() < CFG_HDR {
            return;
        }
        self.rescan(false);
        let ccmd = req[C_VERCMD] & 0x0F;
        let slen = (be16(req, C_LEN) as usize).min(req.len() - CFG_HDR);
        let qstr = &req[CFG_HDR..CFG_HDR + slen];
        let images = self.matching(be16(req, H_MAJOR), req[H_MINOR]);
        let page = if ccmd == 0 { page(qstr) } else { None };
        let (from, count) = page.unwrap_or((0, images.len()));
        for (place, &i) in images.iter().enumerate().skip(from).take(count) {
            let target = self.targets[i].as_ref().unwrap();
            let name = target.name.as_bytes();
            match ccmd {
                0 => {}
                1 if name == qstr => {}
                2 if name.starts_with(qstr) => {}
                1 | 2 => continue,
                3 | 4 => {
                    self.reply_err(client, req, i, ERR_CFGSET);
                    continue;
                }
                _ => {
                    self.reply_err(client, req, i, ERR_BADARG);
                    continue;
                }
            }
            // The file name, and once known "\0<title>\0<title id>": a client
            // reading the name as a C string sees the file name alone. The
            // match above is on the file name.
            let mut string = name.to_vec();
            if let Some(Some(t)) = target.title.get() {
                string.push(0);
                string.extend(t.name.replace('\0', "").as_bytes());
                string.push(0);
                string.extend(format!("{:08X}", t.id).as_bytes());
            } else if page.is_some() {
                string.extend([0, 0]);
            }
            if page.is_some() {
                string.extend(format!("\0{place:04X}{:04X}", images.len()).as_bytes());
            }
            let name = &string[..];
            let mut r = self.header(req, i, CFG_HDR + name.len());
            r[C_BUFCNT..C_BUFCNT + 2].copy_from_slice(&BUFFERS.to_be_bytes());
            r[C_FWVER..C_FWVER + 2].copy_from_slice(&VERSION.to_be_bytes());
            r[C_SECTORS] = MAX_SECTORS as u8;
            r[C_VERCMD] = 0x10 | ccmd;
            r[C_LEN..C_LEN + 2].copy_from_slice(&(name.len() as u16).to_be_bytes());
            r[CFG_HDR..].copy_from_slice(name);
            self.xmit(client, r);
        }
    }

    fn read(&mut self, client: SocketAddrV4, req: &[u8]) {
        let Some(length) = read_length(req) else { return };
        let (major, minor) = (be16(req, H_MAJOR), req[H_MINOR]);
        if major == 0xFFFF || minor == 0xFF {
            return; // addressed to one device, as ATA commands
        }
        let Some(i) = self.matching(major, minor).first().copied() else { return };
        if length == 0 || length > MAX_READ {
            return self.reply_err(client, req, i, ERR_BADARG);
        }
        let offset = u64::from_be_bytes(req[R_OFFSET..R_OFFSET + 8].try_into().expect("8 bytes"));
        self.read_image(client, req, i, offset, length);
    }

    /// Answers a read of image i from memory at once; if it is not there, a
    /// reader answers it later.
    fn read_image(&mut self, client: SocketAddrV4, req: &[u8], i: usize, offset: u64, length: usize) {
        let (major, minor) = self.addr(i);
        let t = self.targets[i].as_mut().unwrap();
        let size = t.sectors * 512;
        if t.source.is_none() {
            t.source = open_source(t).map(Arc::new);
        }
        let source = t.source.clone().filter(|_| offset.checked_add(length as u64).is_some_and(|end| end <= size));
        let Some(source) = source else {
            return data_reply(&self.socket, client, self.verbose, req, major, minor, None);
        };
        let image = cache::Image { id: t.id, source, size };
        if let Some(bytes) = self.cache.read(&image, offset, length, client, req.to_vec(), major, minor) {
            data_reply(&self.socket, client, self.verbose, req, major, minor, Some(&bytes));
        }
    }

    fn ata(&mut self, client: SocketAddrV4, req: &[u8]) {
        if req.len() < ATA_HDR {
            return;
        }
        let major = be16(req, H_MAJOR);
        let minor = req[H_MINOR];
        if major == 0xFFFF || minor == 0xFF {
            return; // ATA commands must be addressed to one device
        }
        let Some(i) = self.matching(major, minor).first().copied() else { return };
        let aflags = req[A_AFLAGS];
        let count = req[A_COUNT] as usize;
        let l = &req[A_LBA..A_LBA + 6];
        let lba = if aflags & AF_EXT != 0 {
            l.iter().rev().fold(0u64, |a, &b| a << 8 | b as u64)
        } else {
            l[0] as u64 | (l[1] as u64) << 8 | (l[2] as u64) << 16 | ((l[3] & 0x0F) as u64) << 24
        };
        let mut status = 0x40u8; // DRDY
        let mut error = 0u8;
        let mut data: Vec<u8> = vec![];
        match req[A_CMDSTAT] {
            0x20 | 0x24 if aflags & AF_WRITE == 0 => {
                if count > MAX_SECTORS {
                    return self.reply_err(client, req, i, ERR_BADARG);
                }
                let t = self.targets[i].as_ref().unwrap();
                if lba + count as u64 > t.sectors {
                    status = 0x41;
                    error = 0x10; // IDNF
                } else {
                    self.read_image(client, req, i, lba * 512, count * 512);
                    return;
                }
            }
            0xEC => data = self.identify(i),
            0xE7 | 0xEA => {} // flush cache: nothing to do
            _ => {
                status = 0x41;
                error = 0x04; // ABRT: writes and everything else
            }
        }
        ata_reply(&self.socket, client, self.verbose, req, major, minor, status, error, &data);
    }

    fn identify(&self, i: usize) -> Vec<u8> {
        let t = self.targets[i].as_ref().unwrap();
        let mut id = vec![0u8; 512];
        let mut w = |n: usize, v: u16| id[n * 2..n * 2 + 2].copy_from_slice(&v.to_le_bytes());
        let s28 = t.sectors.min(0x0FFF_FFFF);
        w(0, 0x0040); // fixed device
        w(1, 16383);
        w(3, 16);
        w(6, 63);
        w(47, 0x8000 | MAX_SECTORS as u16);
        w(49, 0x0200); // LBA
        w(53, 0x0006);
        w(60, s28 as u16);
        w(61, (s28 >> 16) as u16);
        w(80, 0x00F0); // ATA 4..7
        w(83, 0x4400); // LBA48
        w(86, 0x0400);
        w(100, t.sectors as u16);
        w(101, (t.sectors >> 16) as u16);
        w(102, (t.sectors >> 32) as u16);
        let (ma, mi) = self.addr(i);
        ata_str(&mut id, 10, 10, &format!("XVB{ma:04}{mi:03}"));
        ata_str(&mut id, 23, 4, "V0.1");
        ata_str(&mut id, 27, 20, &format!("xvblade {}", t.name));
        id
    }
}

fn usage() -> ! {
    eprintln!("usage: xvblade -d <iso dir> [-p <udp port>] [-s <first shelf>] [-v] [-t]");
    std::process::exit(2)
}

fn main() {
    let mut dir = None;
    let mut port = UDP_PORT;
    let mut shelf = 0u16;
    let mut verbose = false;
    let mut stats = false;
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "-d" => dir = args.next(),
            "-p" => port = args.next().and_then(|s| s.parse().ok()).filter(|&p| p != 0).unwrap_or_else(|| usage()),
            "-s" => shelf = args.next().and_then(|s| s.parse().ok()).filter(|&s| s < 0xFFFF).unwrap_or_else(|| usage()),
            "-v" => verbose = true,
            "-t" => stats = true,
            _ => usage(),
        }
    }
    let Some(dir) = dir else { usage() };
    let socket = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, port)).unwrap_or_else(|e| die(&format!("UDP port {port}"), e));
    eprintln!("xvblade: UDP port {port}");
    Server::open(socket, PathBuf::from(dir), shelf, verbose, stats).run()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_local_networks_are_answered() {
        for ip in ["192.168.1.5", "10.0.2.15", "172.16.0.1", "169.254.3.4", "127.0.0.1"] {
            assert!(is_local(&ip.parse().unwrap()), "{ip}");
        }
        for ip in ["8.8.8.8", "172.32.0.1", "0.0.0.0"] {
            assert!(!is_local(&ip.parse().unwrap()), "{ip}");
        }
    }

    /// The strings a server with 40 images answers a list query with.
    fn listed(test: &str, query: &[u8]) -> Vec<Vec<u8>> {
        let dir = std::env::temp_dir().join(format!("xvblade-{test}-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        for i in 0..40 {
            std::fs::write(dir.join(format!("{i:02}.iso")), [0; 2048]).unwrap();
        }
        let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
        let client = UdpSocket::bind("127.0.0.1:0").unwrap();
        client.set_read_timeout(Some(Duration::from_millis(300))).unwrap();
        let SocketAddr::V4(to) = client.local_addr().unwrap() else { unreachable!() };
        let mut server = Server::open(socket, dir.clone(), 0, false, false);
        let mut req = vec![0u8; CFG_HDR];
        req[H_MAJOR..H_MAJOR + 2].copy_from_slice(&[0xFF, 0xFF]);
        req[H_MINOR] = 0xFF;
        req[C_LEN..C_LEN + 2].copy_from_slice(&(query.len() as u16).to_be_bytes());
        req.extend(query);
        server.config(to, &req);
        let mut answers = vec![];
        let mut buf = [0u8; 2048];
        while let Ok(n) = client.recv(&mut buf) {
            answers.push(buf[CFG_HDR..n].to_vec());
        }
        std::fs::remove_dir_all(&dir).unwrap();
        answers
    }

    #[test]
    fn a_plain_query_lists_every_image() {
        let all = listed("plain", b"");
        assert_eq!(all.len(), 40);
        assert!(all.contains(&b"07.iso".to_vec()));
    }

    #[test]
    fn a_page_has_its_images_and_their_places() {
        let last = listed("page", b"\x0000200020");
        assert_eq!(last.len(), 8);
        for (i, answer) in last.iter().enumerate() {
            assert!(answer.ends_with(format!("\0{:04X}0028", 32 + i).as_bytes()));
            assert_eq!(answer.iter().filter(|&&b| b == 0).count(), 3);
        }
        assert!(listed("beyond", b"\x0000280020").is_empty());
    }

    /// Images (name, sectors) found among files of these names and contents.
    fn grouped(test: &str, files: &[(&str, &[u8])]) -> Vec<(String, u64)> {
        let dir = std::env::temp_dir().join(format!("xvblade-{test}-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let mut list = vec![];
        for (name, data) in files {
            std::fs::write(dir.join(name), data).unwrap();
            list.push((name.to_string(), dir.join(name), version_of(&dir.join(name)).unwrap()));
        }
        let found = group_images(list).iter().map(|f| (f.name.clone(), image_sectors(f))).collect();
        std::fs::remove_dir_all(&dir).unwrap();
        found
    }

    #[test]
    fn a_split_iso_is_one_image() {
        let mut image = vec![0u8; 0x10800];
        image[0x10000..0x10014].copy_from_slice(b"MICROSOFT*XBOX*MEDIA");
        let rest = [0u8; 2048];
        let whole = (image.len() / 512) as u64;
        assert_eq!(grouped("split", &[("G.2.iso", &rest), ("G.1.iso", &image)]), [("G.iso".to_string(), whole + 4)]);
        // versions, not parts
        let two = [("G v1.1.iso".to_string(), whole), ("G v1.2.iso".to_string(), whole)];
        assert_eq!(grouped("versions", &[("G v1.1.iso", &image), ("G v1.2.iso", &image)]), two);
        assert_eq!(grouped("version", &[("G v1.2.iso", &image)]), [("G v1.2.iso".to_string(), whole)]);
    }

    #[test]
    fn only_a_page_query_is_one() {
        assert_eq!(page(b"\x000020001F"), Some((32, 31)));
        for query in [&b""[..], b"\0", b"00200020", b"\0+0200020", b"\0002000200"] {
            assert_eq!(page(query), None);
        }
    }
}
