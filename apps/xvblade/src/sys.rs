// SPDX-License-Identifier: GPL-3.0-or-later
//! What differs between Unix and Windows: reads and writes at an offset, and
//! telling a file from another one put under the same name.

use std::fs::Metadata;
#[cfg(windows)]
use std::{fs::File, io};

#[cfg(unix)]
pub use std::os::unix::fs::FileExt as FileAt;

/// Unix's FileExt for Windows. seek_read and seek_write take the offset with
/// the call, so threads can share a File; they do move its cursor, which
/// nothing here uses.
#[cfg(windows)]
pub trait FileAt {
    fn read_exact_at(&self, buf: &mut [u8], offset: u64) -> io::Result<()>;
    #[allow(dead_code)] // xvbx's
    fn write_all_at(&self, buf: &[u8], offset: u64) -> io::Result<()>;
}

#[cfg(windows)]
impl FileAt for File {
    fn read_exact_at(&self, mut buf: &mut [u8], mut offset: u64) -> io::Result<()> {
        use std::os::windows::fs::FileExt;
        while !buf.is_empty() {
            match self.seek_read(buf, offset) {
                Ok(0) => return Err(io::ErrorKind::UnexpectedEof.into()),
                Ok(n) => {
                    buf = &mut buf[n..];
                    offset += n as u64;
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }

    fn write_all_at(&self, mut buf: &[u8], mut offset: u64) -> io::Result<()> {
        use std::os::windows::fs::FileExt;
        while !buf.is_empty() {
            match self.seek_write(buf, offset) {
                Ok(0) => return Err(io::ErrorKind::WriteZero.into()),
                Ok(n) => {
                    buf = &buf[n..];
                    offset += n as u64;
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }
}

/// Changes when the file under a path is replaced or rewritten.
#[allow(dead_code)] // xvblade's
pub type Stamp = (u64, u64, i64, i64);

/// Device, inode and modification time.
#[cfg(unix)]
#[allow(dead_code)]
pub fn stamp(m: &Metadata) -> Stamp {
    use std::os::unix::fs::MetadataExt;
    (m.dev(), m.ino(), m.mtime(), m.mtime_nsec())
}

/// Creation and modification time: std has no stable way to the file index.
#[cfg(windows)]
#[allow(dead_code)]
pub fn stamp(m: &Metadata) -> Stamp {
    use std::os::windows::fs::MetadataExt;
    (m.creation_time(), m.last_write_time(), 0, 0)
}
