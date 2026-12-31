// SPDX-License-Identifier: GPL-3.0-or-later
//! dualpart: makes the extra partitions (F: and up) of an Xbox hard disk visible to a PC.
//!   dualpart list                  the disks of this PC, and which are an Xbox's
//!   dualpart show <disk>           the partitions of an Xbox disk
//!   dualpart add [options] <disk>  adds or repairs the PC's partition table
//!   dualpart restore <disk> <file> puts back what `add` replaced
//!
//! The Xbox's table (PARTINFO) and the PC's (MBR) fit into sector 0 together: 14 entries of
//! 32 bytes from 0x30, and the last 72 bytes. They share only the places of partitions 13 and
//! 14, which therefore have to be free. The bytes that would say "in use" for those two are
//! CHS addresses in the MBR's first and third entry, which nothing reads any more: the end head
//! stays below 0x80 (for the BIOS) and the start sector even (some tools look at that bit).
//! Windows writes CHS addresses of its own (FE FF FF) into the entry of a partition it formats.
//! So the first and third entry are the Xbox's own partitions, which it never formats, and F:
//! and G: are the second and fourth.
//! A disk over 2 TB needs a GPT: header in sector 1, its list right before X:, where Windows
//! puts it too when it rewrites the table. The usual place, sector 2 and up, is the Xbox's own
//! (sectors 3, 4 and 8 change while it runs).
//! C:, E:, X:, Y: and Z: have a kind no PC knows, so that none gives them a letter or takes
//! their place for free space.

use std::fs::{File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::process::exit;

const SECTOR: u64 = 512;
const MAGIC: &[u8; 16] = b"****PARTINFO****";
const GUARD: (u64, u64) = (0x400, 0xEE8AB0 - 0x400); // X: to the end of E:
const E_FIRST: u64 = 0x55F400;
/// Partitions 1 to 5 (E:, C:, X:, Y:, Z:): the same on every Xbox disk.
const FACTORY: [(u64, u64); 5] = [(E_FIRST, 0x9896B0), (0x465400, 0xFA000), (0x400, 0x177000), (0x177400, 0x177000), (0x2EE400, 0x177000)];
const LETTERS: &str = "ECXYZFGHIJKLMN";
const MBR_AT: usize = 432; // what the PC's part of sector 0 may change
const LIST_SECTORS: u64 = 32; // the GPT's list: 128 entries of 128 bytes
const LIST: u64 = GUARD.0 - LIST_SECTORS;
const EFI: &[u8; 8] = b"EFI PART";
const GPT_XBOX: [u8; 16] = [0x58, 0x4F, 0x42, 0x58, 1, 0, 0, 0x40, 0x80, 0, 1, 0x23, 0x45, 0x67, 0x89, 0xAB];
const GPT_BASIC: [u8; 16] = [0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7];
const GPT_LINUX: [u8; 16] = [0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4];
const MBR_XBOX: u8 = 0xDA;

type Result<T> = std::result::Result<T, String>;

fn fail(msg: impl std::fmt::Display) -> ! {
    eprintln!("dualpart: {msg}");
    exit(1);
}

// ---------------------------------------------------------------- disks

trait Sectors {
    fn count(&self) -> u64;
    fn read(&self, at: u64, count: u64) -> io::Result<Vec<u8>>;
    fn write(&self, at: u64, data: &[u8]) -> io::Result<()>;
}

/// A disk or an image of one.
struct Disk {
    file: File,
    count: u64,
}

impl Sectors for Disk {
    fn count(&self) -> u64 {
        self.count
    }
    fn read(&self, at: u64, count: u64) -> io::Result<Vec<u8>> {
        let mut data = vec![0; (count * SECTOR) as usize];
        (&self.file).seek(SeekFrom::Start(at * SECTOR))?;
        (&self.file).read_exact(&mut data)?;
        Ok(data)
    }
    fn write(&self, at: u64, data: &[u8]) -> io::Result<()> {
        (&self.file).seek(SeekFrom::Start(at * SECTOR))?;
        (&self.file).write_all(data)
    }
}

/// What each system says of a disk: its bytes and its sector size.
#[cfg(any(target_os = "linux", target_os = "macos"))]
mod device {
    use std::ffi::c_ulong;
    use std::fs::File;
    use std::io;
    use std::os::fd::AsRawFd;
    use std::path::{Path, PathBuf};

    extern "C" {
        fn ioctl(fd: i32, request: c_ulong, ...) -> i32;
    }
    fn ask<T: Default>(file: &File, request: c_ulong) -> io::Result<T> {
        let mut value = T::default();
        match unsafe { ioctl(file.as_raw_fd(), request, &mut value as *mut T) } {
            -1 => Err(io::Error::last_os_error()),
            _ => Ok(value),
        }
    }

    pub fn path(name: &str) -> PathBuf {
        std::fs::canonicalize(name).unwrap_or(name.into())
    }
    #[cfg(target_os = "linux")]
    pub fn all() -> Vec<PathBuf> {
        let mut names: Vec<_> = std::fs::read_dir("/sys/block").into_iter().flatten().flatten().map(|e| e.file_name()).collect();
        names.sort();
        names.retain(|n| !["ram", "zram", "dm-", "md", "sr"].iter().any(|p| n.to_string_lossy().starts_with(p)));
        names.retain(|n| std::fs::read_to_string(Path::new("/sys/block").join(n).join("size")).is_ok_and(|s| s.trim() != "0"));
        names.iter().map(|n| Path::new("/dev").join(n)).collect()
    }
    #[cfg(target_os = "macos")]
    pub fn all() -> Vec<PathBuf> {
        (0..32).map(|i| PathBuf::from(format!("/dev/disk{i}"))).filter(|p| p.exists()).collect()
    }
    #[cfg(target_os = "linux")]
    pub fn size(file: &File) -> io::Result<(u64, u32)> {
        let sector = ask::<i32>(file, 0x1268)? as u32; // BLKSSZGET
        Ok((io::Seek::seek(&mut &*file, io::SeekFrom::End(0))?, sector))
    }
    #[cfg(target_os = "macos")]
    pub fn size(file: &File) -> io::Result<(u64, u32)> {
        let sector = ask::<u32>(file, 0x40046418)?; // DKIOCGETBLOCKSIZE
        Ok((ask::<u64>(file, 0x40086419)? * sector as u64, sector)) // DKIOCGETBLOCKCOUNT
    }
    /// The first of the disk's partitions that is mounted.
    pub fn in_use(path: &Path) -> Option<String> {
        let disk = path.to_string_lossy();
        let mounts = std::fs::read_to_string("/proc/mounts").unwrap_or_default();
        let ours = |m: &str| m.strip_prefix(&*disk).is_some_and(|r| r.trim_start_matches('p').chars().all(|c| c.is_ascii_digit()));
        mounts.lines().filter_map(|l| l.split(' ').next()).find(|m| ours(m)).map(String::from)
    }
    /// Whether the system has taken in the new table.
    pub fn look_again(file: &File) -> bool {
        cfg!(target_os = "linux") && unsafe { ioctl(file.as_raw_fd(), 0x125F) } == 0 // BLKRRPART
    }
}

#[cfg(windows)]
mod device {
    use std::ffi::c_void;
    use std::fs::File;
    use std::io;
    use std::os::windows::io::AsRawHandle;
    use std::path::{Path, PathBuf};

    #[link(name = "kernel32")]
    extern "system" {
        fn DeviceIoControl(device: *mut c_void, code: u32, input: *const c_void, input_size: u32, output: *mut c_void, output_size: u32, returned: *mut u32, overlapped: *mut c_void) -> i32;
    }
    fn control(file: &File, code: u32, output: &mut [u64]) -> io::Result<()> {
        let mut returned = 0;
        let to = if output.is_empty() { std::ptr::null_mut() } else { output.as_mut_ptr().cast() };
        match unsafe { DeviceIoControl(file.as_raw_handle().cast(), code, std::ptr::null(), 0, to, output.len() as u32 * 8, &mut returned, std::ptr::null_mut()) } {
            0 => Err(io::Error::last_os_error()),
            _ => Ok(()),
        }
    }

    /// 1 is short for \\.\PhysicalDrive1
    pub fn path(name: &str) -> PathBuf {
        match name.parse::<u32>() {
            Ok(n) => format!(r"\\.\PhysicalDrive{n}").into(),
            Err(_) => name.into(),
        }
    }
    pub fn all() -> Vec<PathBuf> {
        let there = |p: &PathBuf| !matches!(File::open(p), Err(e) if e.kind() == io::ErrorKind::NotFound);
        (0..32).map(|i| path(&i.to_string())).filter(there).collect()
    }
    pub fn size(file: &File) -> io::Result<(u64, u32)> {
        let (mut length, mut geometry) = ([0; 1], [0; 3]);
        control(file, 0x7405C, &mut length)?; // IOCTL_DISK_GET_LENGTH_INFO
        control(file, 0x70000, &mut geometry)?; // IOCTL_DISK_GET_DRIVE_GEOMETRY: bytes a sector are its last 4 bytes
        Ok((length[0], (geometry[2] >> 32) as u32))
    }
    pub fn in_use(_: &Path) -> Option<String> {
        None // Windows itself refuses writes into a mounted volume, and the tables lie outside
    }
    pub fn look_again(file: &File) -> bool {
        control(file, 0x70140, &mut []).is_ok() // IOCTL_DISK_UPDATE_PROPERTIES
    }
}

fn is_image(path: &Path) -> bool {
    std::fs::metadata(path).is_ok_and(|m| m.is_file())
}

fn open(path: &Path, write: bool) -> Result<Disk> {
    let explain = |e: io::Error| match e.kind() {
        io::ErrorKind::PermissionDenied if cfg!(windows) => format!("{}: no access. Start the terminal with \"Run as administrator\"", path.display()),
        io::ErrorKind::PermissionDenied => format!("{}: no access. Run it with sudo", path.display()),
        _ => format!("{}: {e}", path.display()),
    };
    let file = OpenOptions::new().read(true).write(write).open(path).map_err(explain)?;
    let (bytes, sector) = if is_image(path) { (file.metadata().map_err(explain)?.len(), 512) } else { device::size(&file).map_err(explain)? };
    if sector as u64 != SECTOR {
        return Err(format!("{}: its sectors have {sector} bytes here, an Xbox disk's have 512. Try another USB adapter", path.display()));
    }
    Ok(Disk { file, count: bytes / SECTOR })
}

// ---------------------------------------------------------------- partitions

#[derive(Clone, Copy, PartialEq, Debug)]
enum Fs {
    Fatx,
    Exfat,
    Ntfs,
    Fat32,
    Fat16,
    Ext,
    None,
}

impl Fs {
    fn name(self) -> &'static str {
        match self {
            Fs::Fatx => "FATX",
            Fs::Exfat => "exFAT",
            Fs::Ntfs => "NTFS",
            Fs::Fat32 => "FAT32",
            Fs::Fat16 => "FAT16",
            Fs::Ext => "ext2/3/4",
            Fs::None => "not formatted",
        }
    }
    fn of(b: &[u8]) -> Fs {
        match () {
            _ if b.starts_with(b"FATX") => Fs::Fatx,
            _ if &b[3..11] == b"EXFAT   " => Fs::Exfat,
            _ if &b[3..11] == b"NTFS    " => Fs::Ntfs,
            _ if &b[82..87] == b"FAT32" => Fs::Fat32,
            _ if &b[54..58] == b"FAT1" => Fs::Fat16,
            _ if b[1080..1082] == [0x53, 0xEF] => Fs::Ext,
            _ => Fs::None,
        }
    }
}

#[derive(Clone, Copy, Debug)]
struct Part {
    number: usize, // the Xbox's: 6 is F:
    first: u64,
    count: u64,
    fs: Fs,
    visible: bool, // to the PC
}

impl Part {
    fn letter(&self) -> char {
        letter(self.number)
    }
    fn end(&self) -> u64 {
        self.first + self.count
    }
}

fn letter(number: usize) -> char {
    LETTERS.as_bytes()[number - 1] as char
}

fn u32_at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn u64_at(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}

/// Entry `number` of the Xbox's table, if in use: first sector and count, 48 bits each.
fn xbox_entry(sector: &[u8], number: usize) -> Option<(u64, u64)> {
    let e = &sector[48 + 32 * (number - 1)..][..32];
    let high = u32_at(e, 28) as u64;
    (e[19] & 0x80 != 0).then(|| (u32_at(e, 20) as u64 | (high & 0xFFFF) << 32, u32_at(e, 24) as u64 | (high >> 16) << 32))
}

fn set_count(sector: &mut [u8], number: usize, count: u64) {
    let e = &mut sector[48 + 32 * (number - 1)..][..32];
    e[24..28].copy_from_slice(&(count as u32).to_le_bytes());
    e[30..32].copy_from_slice(&((count >> 32) as u16).to_le_bytes());
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Kind {
    Mbr,
    Gpt,
}

/// The PC table that is on the disk now: its kind, and first sector and whether visible of each entry.
struct Old {
    kind: Kind,
    entries: Vec<(u64, bool)>,
    list: Vec<u8>, // GPT's
}

fn old_table(disk: &dyn Sectors, zero: &[u8]) -> io::Result<Option<Old>> {
    if zero[510..512] != [0x55, 0xAA] {
        return Ok(None);
    }
    if zero[446 + 4] != 0xEE {
        let used = (0..4).map(|i| &zero[446 + 16 * i..][..16]).filter(|e| e[4] != 0);
        let entries: Vec<_> = used.map(|e| (u32_at(e, 8) as u64, e[4] != MBR_XBOX)).collect();
        return Ok((!entries.is_empty()).then(|| Old { kind: Kind::Mbr, entries, list: vec![] }));
    }
    let header = disk.read(1, 1)?;
    let at = u64_at(&header, 72);
    if &header[..8] != EFI || !(2..=LIST).contains(&at) || u32_at(&header, 84) != 128 {
        return Ok(None);
    }
    let list = disk.read(at, LIST_SECTORS)?;
    if !list.chunks(128).any(|e| e[..16] == GPT_XBOX) {
        return Ok(None); // not made here
    }
    let entries = list.chunks(128).filter(|e| e[..16] != [0; 16]).map(|e| (u64_at(e, 32), e[..16] != GPT_XBOX)).collect();
    Ok(Some(Old { kind: Kind::Gpt, entries, list }))
}

/// The partitions from F: up. A FATX one is hidden, so that no PC offers to format it, unless
/// the table on the disk shows it already.
fn extra_parts(disk: &dyn Sectors, zero: &[u8], old: Option<&Old>) -> Result<Vec<Part>> {
    if &zero[..16] != MAGIC {
        return Err("no Xbox partition table (PARTINFO) on this disk. FATXplorer writes one when it formats a disk with one".into());
    }
    for (i, place) in FACTORY.iter().enumerate() {
        if xbox_entry(zero, i + 1) != Some(*place) {
            return Err(format!("{}: is not at its factory place, so this is no layout dualpart knows", letter(i + 1)));
        }
    }
    let mut parts: Vec<Part> = vec![];
    for number in 6..=14 {
        let Some((first, count)) = xbox_entry(zero, number) else { continue };
        let c = letter(number);
        if number > 12 {
            if old.is_some() {
                break; // not the Xbox's: bytes of the PC's table that is there
            }
            return Err(format!("partition {number} ({c}:) is in use. The PC's table needs its place"));
        }
        if first < GUARD.0 + GUARD.1 || count < 8 || count > disk.count() || first > disk.count() - count {
            return Err(format!("{c}: does not lie between E: and the end of the disk. Is this the whole disk?"));
        }
        let fs = Fs::of(&disk.read(first, 8).map_err(|e| format!("reading {c}: {e}"))?);
        let shown = old.is_some_and(|o| o.entries.contains(&(first, true)));
        parts.push(Part { number, first, count, fs, visible: fs != Fs::Fatx || shown });
    }
    let mut order = parts.clone();
    order.sort_by_key(|p| p.first);
    if let Some(w) = order.windows(2).find(|w| w[0].end() > w[1].first) {
        return Err(format!("{}: and {}: overlap", w[0].letter(), w[1].letter()));
    }
    Ok(parts)
}

// ---------------------------------------------------------------- the PC's table

fn crc32(data: &[u8]) -> u32 {
    !data.iter().fold(!0, |crc, b| (0..8).fold(crc ^ *b as u32, |c, _| c >> 1 ^ (0xEDB88320 & (c & 1).wrapping_neg())))
}

fn random() -> [u8; 16] {
    use std::hash::{BuildHasher, Hasher};
    let one = || std::collections::hash_map::RandomState::new().build_hasher().finish();
    ((one() as u128) << 64 | one() as u128).to_le_bytes()
}

fn new_guid() -> [u8; 16] {
    let mut g = random();
    g[7] = g[7] & 0x0F | 0x40;
    g[8] = g[8] & 0x3F | 0x80;
    g
}

#[derive(Debug)]
struct Plan {
    kind: Kind,
    parts: Vec<Part>,
    writes: Vec<(u64, Vec<u8>)>, // in this order; sector 0 is the last
    warnings: Vec<String>,
}

/// What to write for the disk's partitions. `show`: letters of FATX partitions to be formatted on the PC.
fn plan(disk: &dyn Sectors, want: Option<Kind>, show: &str) -> Result<Plan> {
    let failed = |e: io::Error| format!("reading the disk: {e}");
    let total = disk.count();
    if total < GUARD.0 + GUARD.1 {
        return Err("too small for an Xbox disk".into());
    }
    let mut zero = disk.read(0, 1).map_err(failed)?;
    let old = old_table(disk, &zero).map_err(failed)?;
    let mut parts = extra_parts(disk, &zero, old.as_ref())?;
    let mut warnings = vec![];
    if parts.is_empty() {
        return Err("no partitions after E:, so there is nothing to show to a PC".into());
    }
    for c in show.chars() {
        let p = parts.iter_mut().find(|p| p.letter() == c).ok_or(format!("there is no {c}: after E: on this disk"))?;
        p.visible = true;
    }
    let mbr_fits = parts.len() <= 2 && parts.iter().all(|p| p.first <= u32::MAX as u64 && p.count <= u32::MAX as u64 && p.end() <= 1 << 32);
    let kind = want.unwrap_or(if mbr_fits { Kind::Mbr } else { Kind::Gpt });
    if kind == Kind::Mbr && !mbr_fits {
        return Err("an MBR has room for two partitions after E: and ends at 2 TB. This disk needs a GPT".into());
    }

    let header = disk.read(1, 1).map_err(failed)?;
    let had_gpt = &header[..8] == EFI;
    let mut writes = vec![];
    let mut rows = vec![(GUARD.0, GUARD.1, MBR_XBOX, GPT_XBOX, "Xbox C E X Y Z".to_string())];
    let before = zero.clone();
    let id = if zero[510..512] == [0x55, 0xAA] && zero[440..444] != [0; 4] { zero[440..444].to_vec() } else { random()[..4].to_vec() };

    if kind == Kind::Gpt {
        let list_now = disk.read(LIST, LIST_SECTORS).map_err(failed)?;
        let ours = old.as_ref().is_some_and(|o| o.kind == Kind::Gpt) || had_gpt && list_now.chunks(128).any(|e| e[..16] == GPT_XBOX);
        if !ours && header.iter().chain(&list_now).any(|b| *b != 0) {
            return Err("there is something unknown where the GPT would go (sector 1 or 0x3E0 to 0x3FF)".into());
        }
        let last = total - 1 - LIST_SECTORS; // the GPT's copy lies from here to the end
        for p in parts.iter_mut().filter(|p| p.end() > last) {
            let c = p.letter();
            if p.fs != Fs::None && !(p.fs == Fs::Fatx && p.visible) {
                return Err(format!("{c}: reaches into the last {} sectors of the disk, where a GPT keeps its copy. It has to be made smaller first, which only works by formatting it: \
                    copy its files away{}", LIST_SECTORS + 1, if p.fs == Fs::Fatx { format!(", then use --pc {c}") } else { ", then make it smaller".into() }));
            }
            p.count = last.saturating_sub(p.first) & !7;
            if p.count == 0 {
                return Err(format!("{c}: is too small"));
            }
            set_count(&mut zero, p.number, p.count);
            if p.fs == Fs::Fatx {
                warnings.push(format!("ALL FILES ON {c}: ARE LOST with this step already: it gets a little smaller, to make room for the end of the GPT"));
            }
        }
    }
    for p in &parts {
        let (mbr, gpt) = match p.fs {
            _ if !p.visible => (MBR_XBOX, GPT_XBOX),
            Fs::Fat32 => (0x0C, GPT_BASIC),
            Fs::Fat16 => (0x0E, GPT_BASIC),
            Fs::Ext => (0x83, GPT_LINUX),
            _ => (0x07, GPT_BASIC),
        };
        rows.push((p.first, p.count, mbr, gpt, format!("Xbox {}", p.letter())));
        if p.fs == Fs::Fatx && p.visible && !warnings.iter().any(|w| w.contains(&format!("ON {}:", p.letter()))) {
            warnings.push(format!("{0}: is still FATX. Windows will offer to format it: that deletes all files on {0}:, so copy them away first", p.letter()));
        }
    }

    zero[MBR_AT..].fill(0);
    zero[440..444].copy_from_slice(&id);
    zero[510..].copy_from_slice(&[0x55, 0xAA]);
    let set = |zero: &mut [u8], i: usize, first: u64, count: u64, kind: u8| {
        let e = &mut zero[446 + 16 * i..][..16];
        e[..8].copy_from_slice(&[0, 0, 2, 0, kind, 0, 2, 0]); // CHS: see the top
        e[8..12].copy_from_slice(&(first as u32).to_le_bytes());
        e[12..].copy_from_slice(&(count.min(u32::MAX as u64) as u32).to_le_bytes());
    };
    if kind == Kind::Mbr {
        set(&mut zero, 0, GUARD.0, E_FIRST - GUARD.0, MBR_XBOX);
        set(&mut zero, 2, E_FIRST, GUARD.0 + GUARD.1 - E_FIRST, MBR_XBOX);
        for (i, r) in [1, 3].into_iter().zip(&rows[1..]) {
            set(&mut zero, i, r.0, r.1, r.2);
            let (now, was) = (&mut zero[446 + 16 * i..][..16], &before[446 + 16 * i..][..16]);
            if now[4] == was[4] && now[8..] == was[8..] {
                now.copy_from_slice(was); // Windows' CHS addresses do no harm here
            }
        }
        let free = |s: u64| parts.iter().all(|p| s < p.first || s >= p.end());
        for s in [1, total - 1] {
            if free(s) && &disk.read(s, 1).map_err(failed)?[..8] == EFI {
                writes.push((s, vec![0; SECTOR as usize])); // of a GPT that no longer counts
            }
        }
    } else {
        set(&mut zero, 0, 1, total - 1, 0xEE);
        let known = old.as_ref().map_or(&[][..], |o| &o.list);
        let mut list = vec![0; (LIST_SECTORS * SECTOR) as usize];
        for (e, r) in list.chunks_mut(128).zip(&rows) {
            let id = known.chunks(128).find(|k| k[..16] != [0; 16] && u64_at(k, 32) == r.0).map_or_else(new_guid, |k| k[16..32].try_into().unwrap());
            e[..16].copy_from_slice(&r.3);
            e[16..32].copy_from_slice(&id);
            e[32..40].copy_from_slice(&r.0.to_le_bytes());
            e[40..48].copy_from_slice(&(r.0 + r.1 - 1).to_le_bytes());
            for (to, c) in e[56..].chunks_mut(2).zip(r.4.encode_utf16()) {
                to.copy_from_slice(&c.to_le_bytes());
            }
        }
        let disk_id = if known.is_empty() { new_guid() } else { header[56..72].try_into().unwrap() };
        let make = |me: u64, other: u64, at: u64| {
            let mut h = vec![0; SECTOR as usize];
            h[..8].copy_from_slice(EFI);
            for (at, v) in [(8, 0x10000), (12, 92), (80, 128), (84, 128), (88, crc32(&list))] {
                h[at..at + 4].copy_from_slice(&u32::to_le_bytes(v));
            }
            for (to, v) in [(24, me), (32, other), (40, GUARD.0), (48, total - 2 - LIST_SECTORS), (72, at)] {
                h[to..to + 8].copy_from_slice(&u64::to_le_bytes(v));
            }
            h[56..72].copy_from_slice(&disk_id);
            let crc = crc32(&h[..92]);
            h[16..20].copy_from_slice(&crc.to_le_bytes());
            h
        };
        let copy = total - 1 - LIST_SECTORS;
        let (first, second) = (make(1, total - 1, LIST), make(total - 1, 1, copy));
        writes.extend([(copy, list.clone()), (total - 1, second), (LIST, list), (1, first)]);
    }
    writes.push((0, zero));
    let mut different = vec![];
    for (at, data) in writes {
        if disk.read(at, data.len() as u64 / SECTOR).map_err(failed)? != data {
            different.push((at, data));
        }
    }
    Ok(Plan { kind, parts, writes: different, warnings })
}

// ---------------------------------------------------------------- the file `restore` takes

const BACKUP: &[u8; 8] = b"DUALPT1\n";

/// What is on the disk now where the plan writes.
fn backup(disk: &dyn Sectors, writes: &[(u64, Vec<u8>)]) -> io::Result<Vec<u8>> {
    let mut out = BACKUP.to_vec();
    out.extend(disk.count().to_le_bytes());
    for (at, data) in writes {
        out.extend(at.to_le_bytes());
        out.extend((data.len() as u64 / SECTOR).to_le_bytes());
        out.extend(disk.read(*at, data.len() as u64 / SECTOR)?);
    }
    Ok(out)
}

fn read_backup(mut b: &[u8], total: u64) -> Result<Vec<(u64, Vec<u8>)>> {
    if b.len() < 16 || &b[..8] != BACKUP {
        return Err("not a backup of dualpart's".into());
    }
    if u64_at(b, 8) != total {
        return Err("this backup is of another disk (its size differs)".into());
    }
    b = &b[16..];
    let mut writes = vec![];
    while !b.is_empty() {
        let (at, count) = if b.len() >= 16 { (u64_at(b, 0), u64_at(b, 8)) } else { (0, u64::MAX) };
        if count > LIST_SECTORS || at > total - count || b.len() < 16 + (count * SECTOR) as usize {
            return Err("the backup is damaged".into());
        }
        let end = 16 + (count * SECTOR) as usize;
        writes.push((at, b[16..end].to_vec()));
        b = &b[end..];
    }
    Ok(writes)
}

/// Writes and reads it back.
fn write_all(disk: &dyn Sectors, writes: &[(u64, Vec<u8>)]) -> Result<()> {
    for (at, data) in writes {
        disk.write(*at, data).map_err(|e| format!("writing sector {at}: {e}"))?;
    }
    for (at, data) in writes {
        if disk.read(*at, data.len() as u64 / SECTOR).map_err(|e| format!("reading sector {at} back: {e}"))? != *data {
            return Err(format!("sector {at} does not read back as written"));
        }
    }
    Ok(())
}

// ---------------------------------------------------------------- commands

fn size(sectors: u64) -> String {
    let bytes = (sectors * SECTOR) as f64;
    match bytes {
        b if b >= 1e12 => format!("{:.2} TB", b / 1e12),
        b if b >= 1e9 => format!("{:.1} GB", b / 1e9),
        b => format!("{:.0} MB", b / 1e6),
    }
}

fn print_parts(parts: &[Part]) {
    println!("  C: E: X: Y: Z:  {:>9}  FATX           hidden (use FATXplorer or gvfs-fatxdon)", size(GUARD.1));
    for p in parts {
        let seen = match (p.visible, p.fs) {
            (false, _) => "hidden, so that no PC offers to format it",
            (true, Fs::Fatx | Fs::None) => "visible, to be formatted",
            _ => "visible",
        };
        println!("  {}:              {:>9}  {:<13}  {seen}", p.letter(), size(p.count), p.fs.name());
    }
}

fn list() {
    for path in device::all() {
        let what = match open(&path, false).and_then(|d| Ok((d.count, d.read(0, 1).map_err(|e| format!("{}: {e}", path.display()))?))) {
            Ok((count, zero)) => format!("{}  {:>9}  {}", path.display(), size(count), if &zero[..16] == MAGIC { "Xbox disk" } else { "" }),
            Err(e) => e,
        };
        println!("{}", what.trim_end());
    }
}

fn show(path: &Path) -> Result<()> {
    let disk = open(path, false)?;
    let failed = |e: io::Error| format!("reading the disk: {e}");
    let zero = disk.read(0, 1).map_err(failed)?;
    let old = old_table(&disk, &zero).map_err(failed)?;
    println!("{}, {}", path.display(), size(disk.count));
    let parts = extra_parts(&disk, &zero, old.as_ref())?;
    print_parts(&parts);
    let name = old.as_ref().map(|o| if o.kind == Kind::Mbr { "MBR" } else { "GPT" });
    match (name, plan(&disk, old.as_ref().map(|o| o.kind), "")) {
        (_, Err(e)) => println!("PC partition table: {} ({e})", name.unwrap_or("none")),
        (None, _) => println!("PC partition table: none yet, \"dualpart add\" makes one"),
        (Some(n), Ok(p)) if p.writes.is_empty() => println!("PC partition table: {n}, matches the Xbox's"),
        (Some(n), _) => println!("PC partition table: {n}, does not match the Xbox's; \"dualpart add\" repairs it"),
    }
    Ok(())
}

fn confirmed(yes: bool) -> bool {
    if yes {
        return true;
    }
    print!("Type yes to write: ");
    let _ = io::stdout().flush();
    let mut line = String::new();
    io::stdin().read_line(&mut line).is_ok() && line.trim().eq_ignore_ascii_case("yes")
}

fn finish(disk: &Disk, path: &Path) -> Result<()> {
    disk.file.sync_all().map_err(|e| e.to_string())?;
    if is_image(path) || device::look_again(&disk.file) {
        println!("Done.");
    } else {
        println!("Done. Unplug the disk and plug it in again, so that this PC sees the change.");
    }
    Ok(())
}

fn open_to_write(path: &Path) -> Result<Disk> {
    match device::in_use(path) {
        Some(p) => Err(format!("{p} is mounted. Unmount it first")),
        None => open(path, true),
    }
}

fn add(path: &Path, want: Option<Kind>, show: &str, file: Option<PathBuf>, yes: bool) -> Result<()> {
    let disk = open_to_write(path)?;
    let plan = plan(&disk, want, show)?;
    println!("{}, {}, partition table for the PC: {}", path.display(), size(disk.count), if plan.kind == Kind::Mbr { "MBR" } else { "GPT" });
    print_parts(&plan.parts);
    if plan.writes.is_empty() {
        println!("The table is there already, nothing to do.");
        return Ok(());
    }
    for w in &plan.warnings {
        println!("WARNING: {w}");
    }
    for p in plan.parts.iter().filter(|p| !p.visible) {
        println!("To use {0}: on a PC, copy its files away and run this again with --pc {0}, then format it.", p.letter());
    }
    if !confirmed(yes) {
        return Err("nothing written".into());
    }
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_secs());
    let free = || (0..).map(|i| PathBuf::from(format!("dualpart-backup-{}.bin", now + i))).find(|f| !f.exists()).unwrap();
    let file = file.unwrap_or_else(free);
    let saved = backup(&disk, &plan.writes).map_err(|e| format!("reading the disk: {e}"))?;
    let mut out = File::create_new(&file).map_err(|e| format!("{}: {e}. Nothing written to the disk", file.display()))?;
    out.write_all(&saved).and_then(|_| out.sync_all()).map_err(|e| format!("{}: {e}. Nothing written to the disk", file.display()))?;
    println!("What was there before is in {}; \"dualpart restore\" puts it back.", file.display());
    write_all(&disk, &plan.writes)?;
    finish(&disk, path)
}

fn restore(path: &Path, file: &Path, yes: bool) -> Result<()> {
    let disk = open_to_write(path)?;
    let saved = std::fs::read(file).map_err(|e| format!("{}: {e}", file.display()))?;
    let writes = read_backup(&saved, disk.count)?;
    let zero = disk.read(0, 1).map_err(|e| format!("reading the disk: {e}"))?;
    if &zero[..16] != MAGIC {
        return Err("no Xbox partition table (PARTINFO) on this disk: is it the right one?".into());
    }
    println!("{}, {}: puts back {} sectors", path.display(), size(disk.count), writes.iter().map(|w| w.1.len() as u64 / SECTOR).sum::<u64>());
    if !confirmed(yes) {
        return Err("nothing written".into());
    }
    write_all(&disk, &writes)?;
    finish(&disk, path)
}

const USAGE: &str = "dualpart: makes the extra partitions (F: and up) of an Xbox hard disk visible to a PC

dualpart list                        the disks of this PC, and which are an Xbox's
dualpart show <disk>                 the partitions of an Xbox disk
dualpart add [options] <disk>        adds or repairs the PC's partition table
  --pc F,G                         also show these FATX partitions, to format them on the PC
  --mbr, --gpt                     instead of MBR up to 2 TB and G:, GPT above
  --backup <file>                  where to keep what was there (default: dualpart-backup-<time>.bin)
  --yes                            do not ask
dualpart restore [--yes] <disk> <file>  puts back what add replaced

<disk> is a whole disk (/dev/sdb; on Windows its number, as list shows it) or an image file.
C:, E:, X:, Y:, Z: and the Xbox's own table stay as they are.";

fn main() {
    let (mut words, mut want, mut show_too, mut file, mut yes) = (vec![], None, String::new(), None, false);
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--mbr" => want = Some(Kind::Mbr),
            "--gpt" => want = Some(Kind::Gpt),
            "--yes" => yes = true,
            "--pc" => show_too = args.next().unwrap_or_else(|| fail("--pc needs letters, as in --pc F,G")).to_ascii_uppercase().replace([',', ':', ' '], ""),
            "--backup" => file = Some(PathBuf::from(args.next().unwrap_or_else(|| fail("--backup needs a file")))),
            "-h" | "--help" => return println!("{USAGE}"),
            _ if a.starts_with('-') => fail(format!("unknown option {a}")),
            _ => words.push(a),
        }
    }
    let words: Vec<&str> = words.iter().map(String::as_str).collect();
    let done = match words[..] {
        ["list"] => return list(),
        ["show", disk] => show(&device::path(disk)),
        ["add", disk] => add(&device::path(disk), want, &show_too, file, yes),
        ["restore", disk, from] => restore(&device::path(disk), Path::new(from), yes),
        _ => {
            eprintln!("{USAGE}");
            exit(2);
        }
    };
    if let Err(e) = done {
        fail(e);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;
    use std::collections::BTreeMap;

    /// A disk of any size, zero where nothing was written.
    struct Fake(u64, RefCell<BTreeMap<u64, Vec<u8>>>);
    impl Sectors for Fake {
        fn count(&self) -> u64 {
            self.0
        }
        fn read(&self, at: u64, count: u64) -> io::Result<Vec<u8>> {
            assert!(at + count <= self.0);
            Ok((at..at + count).flat_map(|s| self.1.borrow().get(&s).cloned().unwrap_or(vec![0; 512])).collect())
        }
        fn write(&self, at: u64, data: &[u8]) -> io::Result<()> {
            assert!(at + data.len() as u64 / 512 <= self.0);
            for (i, d) in data.chunks(512).enumerate() {
                self.1.borrow_mut().insert(at + i as u64, d.to_vec());
            }
            Ok(())
        }
    }

    const F: u64 = 0xEE8AB0;
    fn fs_sector(fs: Fs) -> Vec<u8> {
        let mut b = vec![0; 4096];
        match fs {
            Fs::Fatx => b[..4].copy_from_slice(b"FATX"),
            Fs::Exfat => b[3..11].copy_from_slice(b"EXFAT   "),
            Fs::Ntfs => b[3..11].copy_from_slice(b"NTFS    "),
            Fs::Fat32 => b[82..87].copy_from_slice(b"FAT32"),
            Fs::Fat16 => b[54..58].copy_from_slice(b"FAT1"),
            Fs::Ext => b[1080..1082].copy_from_slice(&[0x53, 0xEF]),
            Fs::None => {}
        }
        b
    }
    /// A disk with these partitions from F: up, as FATXplorer writes the table.
    fn disk(total: u64, extra: &[(u64, u64, Fs)]) -> Fake {
        let d = Fake(total, Default::default());
        let mut zero = vec![0; 512];
        zero[..16].copy_from_slice(MAGIC);
        let all = FACTORY.iter().map(|p| (p.0, p.1, Fs::Fatx)).chain(extra.iter().copied());
        for (i, (first, count, fs)) in all.enumerate() {
            let e = &mut zero[48 + 32 * i..][..32];
            e[..6].copy_from_slice(b"XBOX E");
            e[19] = 0x80;
            e[20..24].copy_from_slice(&(first as u32).to_le_bytes());
            e[28..30].copy_from_slice(&((first >> 32) as u16).to_le_bytes());
            set_count(&mut zero, i + 1, count);
            d.write(first, &fs_sector(fs)).unwrap();
        }
        d.write(0, &zero).unwrap();
        d
    }
    fn apply(d: &Fake, want: Option<Kind>, show: &str) -> Plan {
        let p = plan(d, want, show).unwrap();
        write_all(d, &p.writes).unwrap();
        assert!(plan(d, Some(p.kind), "").unwrap().writes.is_empty(), "a second run changes nothing");
        p
    }
    fn mbr(d: &Fake) -> Vec<(u8, u32, u32)> {
        let z = d.read(0, 1).unwrap();
        (0..4).map(|i| (z[450 + 16 * i], u32_at(&z, 454 + 16 * i), u32_at(&z, 458 + 16 * i))).collect()
    }

    #[test]
    fn mbr_beside_the_xbox_table() {
        let d = disk(1 << 30, &[(F, 0x1000000, Fs::Exfat), (F + 0x1000000, 0x2000000, Fs::Fat32)]);
        let before = d.read(0, 1).unwrap();
        assert_eq!(apply(&d, None, "").kind, Kind::Mbr);
        let after = d.read(0, 1).unwrap();
        assert_eq!(before[..432], after[..432]);
        assert_eq!(after[510..], [0x55, 0xAA]);
        assert_eq!(mbr(&d), [(0xDA, 0x400, 0x55F000), (7, F as u32, 0x1000000), (0xDA, 0x55F400, 0x9896B0), (0xC, F as u32 + 0x1000000, 0x2000000)]);
        assert_eq!((1..=14).filter(|n| xbox_entry(&after, *n).is_some()).count(), 7);
    }

    /// The flags of partitions 13 and 14: bit 31 for the BIOS, bit 0 for older tools.
    #[test]
    fn partitions_13_and_14_stay_free() {
        let d = disk(1 << 30, &[(F, 0x100000, Fs::Ntfs), (F + 0x100000, 0x100000, Fs::Ext)]);
        for kind in [Kind::Mbr, Kind::Gpt] {
            apply(&d, Some(kind), "");
            let z = d.read(0, 1).unwrap();
            for at in [448, 480] {
                assert_eq!(u32_at(&z, at) & 0x80000001, 0);
            }
        }
    }

    /// Windows gives the entry of a partition it formats its own CHS addresses.
    #[test]
    fn formatted_by_windows() {
        let d = disk(1 << 30, &[(F, 0x100000, Fs::Exfat), (F + 0x100000, 0x100000, Fs::Exfat)]);
        apply(&d, None, "");
        let mut z = d.read(0, 1).unwrap();
        for e in [446 + 16, 446 + 48] {
            z[e + 1..e + 4].fill(0xFF);
            z[e + 5..e + 8].copy_from_slice(&[0xFE, 0xFF, 0xFF]);
        }
        d.write(0, &z).unwrap();
        assert!(xbox_entry(&z, 13).is_none() && xbox_entry(&z, 14).is_none());
        assert!(plan(&d, None, "").unwrap().writes.is_empty(), "nothing to repair");
        for e in [446, 446 + 32] {
            z[e + 5..e + 8].copy_from_slice(&[0xFE, 0xFF, 0xFF]); // would be partitions 13 and 14
        }
        d.write(0, &z).unwrap();
        assert!(xbox_entry(&z, 13).is_some() && xbox_entry(&z, 14).is_some());
        apply(&d, None, "");
        let z = d.read(0, 1).unwrap();
        assert!(xbox_entry(&z, 13).is_none() && xbox_entry(&z, 14).is_none());
    }

    #[test]
    fn fatx_is_hidden_until_asked_for() {
        let d = disk(1 << 30, &[(F, 0x1000000, Fs::Fatx), (F + 0x1000000, 0x1000000, Fs::Fatx)]);
        apply(&d, None, "");
        assert_eq!(mbr(&d).map_types(), [0xDA, 0xDA, 0xDA, 0xDA]);
        let p = apply(&d, None, "G"); // and stays visible (apply runs it again without the letter)
        assert_eq!(p.warnings.len(), 1);
        assert_eq!(mbr(&d).map_types(), [0xDA, 0xDA, 0xDA, 7]);
        assert!(plan(&d, None, "H").is_err());
    }
    trait Types {
        fn map_types(&self) -> [u8; 4];
    }
    impl Types for Vec<(u8, u32, u32)> {
        fn map_types(&self) -> [u8; 4] {
            [self[0].0, self[1].0, self[2].0, self[3].0]
        }
    }

    fn check_gpt(d: &Fake) -> Vec<(u64, u64)> {
        let mut found = vec![];
        for (me, other, at) in [(1, d.0 - 1, LIST), (d.0 - 1, 1, d.0 - 33)] {
            let mut h = d.read(me, 1).unwrap();
            let crc = u32_at(&h, 16);
            h[16..20].fill(0);
            assert_eq!(crc, crc32(&h[..92]));
            assert_eq!((&h[..8], u64_at(&h, 24), u64_at(&h, 32), u64_at(&h, 72)), (&EFI[..], me, other, at));
            let list = d.read(at, 32).unwrap();
            assert_eq!(u32_at(&h, 88), crc32(&list));
            let (low, high) = (u64_at(&h, 40), u64_at(&h, 48));
            found = list.chunks(128).filter(|e| e[0] != 0).map(|e| (u64_at(e, 32), u64_at(e, 40))).collect();
            assert!(found.iter().all(|p| p.0 >= low && p.1 <= high && p.0 < p.1));
        }
        found
    }

    #[test]
    fn four_terabytes() {
        let total = 0x1D1C0BEB0;
        let d = disk(total, &[(F, total - F, Fs::Fatx)]);
        d.write(total - 1, &d.read(0, 1).unwrap()).unwrap(); // the copy FATXplorer leaves there
        assert!(plan(&d, None, "").unwrap_err().contains("--pc F"));
        assert!(plan(&d, Some(Kind::Mbr), "F").is_err());
        let p = apply(&d, None, "F");
        assert!(p.warnings.iter().any(|w| w.contains("LOST")));
        let (first, count) = xbox_entry(&d.read(0, 1).unwrap(), 6).unwrap();
        assert_eq!((first, count % 8), (F, 0));
        assert!(first + count <= total - 33 && first + count > total - 48);
        assert_eq!(check_gpt(&d), [(0x400, F - 1), (F, F + count - 1)]);
    }

    #[test]
    fn gpt_keeps_its_ids_and_the_xbox_sectors() {
        let d = disk(1 << 30, &[(F, 0x1000000, Fs::Exfat)]);
        for s in [3, 4, 8, 9] {
            d.write(s, &[s as u8; 512]).unwrap();
        }
        apply(&d, Some(Kind::Gpt), "");
        let ids = d.read(LIST, 1).unwrap();
        d.write(F, &fs_sector(Fs::Ext)).unwrap(); // formatted anew: only the kind changes
        apply(&d, Some(Kind::Gpt), "");
        let now = d.read(LIST, 1).unwrap();
        assert_eq!((&ids[144..160], &now[128..144]), (&now[144..160], &GPT_LINUX[..]));
        check_gpt(&d);
        for s in [3, 4, 8, 9] {
            assert_eq!(d.read(s, 1).unwrap(), [s as u8; 512]);
        }
        // the list somewhere else: found there, and put back
        let (list, mut h) = (d.read(LIST, 32).unwrap(), d.read(1, 1).unwrap());
        d.write(0x100, &list).unwrap();
        d.write(LIST, &[0; 32 * 512]).unwrap();
        h[72..80].copy_from_slice(&0x100u64.to_le_bytes());
        d.write(1, &h).unwrap();
        apply(&d, Some(Kind::Gpt), "");
        assert_eq!(d.read(LIST, 32).unwrap(), list);
        apply(&d, Some(Kind::Mbr), "");
        assert_eq!((d.read(1, 1).unwrap()[0], d.read(d.0 - 1, 1).unwrap()[0]), (0, 0));
    }

    #[test]
    fn backup_puts_everything_back() {
        let total = 0x1D1C0BEB0;
        let d = disk(total, &[(F, total - F, Fs::Fatx)]);
        d.write(total - 1, &[7; 512]).unwrap();
        let before = [d.read(0, 0x400).unwrap(), d.read(total - 40, 40).unwrap()];
        let p = plan(&d, None, "F").unwrap();
        let saved = backup(&d, &p.writes).unwrap();
        write_all(&d, &p.writes).unwrap();
        assert!(read_backup(&saved, total - 1).is_err());
        assert!(read_backup(&saved[..saved.len() - 1], total).is_err());
        assert!(read_backup(b"something else....", total).is_err());
        write_all(&d, &read_backup(&saved, total).unwrap()).unwrap();
        assert!(before == [d.read(0, 0x400).unwrap(), d.read(total - 40, 40).unwrap()]);
    }

    #[test]
    fn refuses_what_it_does_not_know() {
        let one = [(F, 0x1000000, Fs::Exfat)];
        assert!(plan(&Fake(1 << 30, Default::default()), None, "").is_err()); // no Xbox table
        assert!(plan(&disk(1 << 30, &[]), None, "").is_err());
        assert!(plan(&disk(1 << 30, &[(F, 1 << 30, Fs::Exfat)]), None, "").is_err()); // past the end
        assert!(plan(&disk(1 << 30, &[(F - 8, 0x1000, Fs::Exfat)]), None, "").is_err()); // in E:
        assert!(plan(&disk(1 << 30, &[(F, 0x1000, Fs::Exfat), (F + 0xFFF, 0x1000, Fs::Exfat)]), None, "").is_err());
        let many: Vec<_> = (0..8).map(|i| (F + i * 0x1000, 0x1000, Fs::Exfat)).collect();
        assert!(plan(&disk(1 << 30, &many), None, "").unwrap_err().contains("13"));
        for (n, kind) in [(2, Kind::Mbr), (3, Kind::Gpt), (7, Kind::Gpt)] {
            assert_eq!(plan(&disk(1 << 30, &many[..n]), None, "").unwrap().kind, kind);
        }
        let d = disk(1 << 30, &one);
        d.write(LIST + 5, &[1; 512]).unwrap();
        assert!(plan(&d, Some(Kind::Gpt), "").is_err()); // something of the Xbox's
        assert!(plan(&d, Some(Kind::Mbr), "").is_ok());
        let d = disk(1 << 30, &one);
        let mut zero = d.read(0, 1).unwrap();
        set_count(&mut zero, 1, 0x1000);
        d.write(0, &zero).unwrap();
        assert!(plan(&d, None, "").unwrap_err().contains("E:"));
    }

    #[test]
    fn crc() {
        assert_eq!(crc32(b"123456789"), 0xCBF43926);
    }
}
