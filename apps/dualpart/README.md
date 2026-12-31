# dualpart

Makes the extra partitions of an original Xbox's hard disk (F: and up) visible to a PC,
so that F: and G: can be exFAT or NTFS and get drive letters like any other disk's.
The Xbox still finds all its partitions.

**In testing:** the MBR works on one 160 GB disk: a 1.4 console boots from it and plays
games from the exFAT F:, and Linux mounts F: over a USB adapter. Windows, G:, NTFS, GPT and
disks over 2 TB were only checked with disk images. **Back up the disk first.**

It is a command line tool for now, on purpose. A user-friendly one with windows and buttons
is planned.

- C:, E:, X:, Y: and Z: stay FATX, at their places, and are not touched. On a PC, use
  FATXplorer or gvfs-fatxdon for them.
- The Xbox reads F: and G: with [`fsd`](../../README.md#other-file-systems) and
  `fatfsd` (exFAT, FAT32), `ntfsd` or `ext4d`. The dashboard and the plugins stay on C:
  and E:.
- The disk needs an Xbox partition table, as FATXplorer or XBPartitioner write it.
  dualpart refuses a disk without one.

## Use

Connect the Xbox's disk to the PC, unlocked, and open a terminal: on Windows with "Run as
administrator", on Linux with `sudo`.

1. `dualpart list` shows the disks. On Windows a disk is just its number.
2. `dualpart show 1` (or `/dev/sdb`) shows the partitions. Check that it is the right disk.
3. **Copy everything you want to keep off F:** (with FATXplorer): formatting deletes it.
4. `dualpart add --pc F 1` writes the PC's partition table. It asks first, and keeps what
   was there in a small file.
5. Format F: in Windows as exFAT, with the default size. In Linux: `mkfs.exfat /dev/sdb2`.
6. Put `fsd.dll` and `fatfsd.dll` into `E:\Cerbios\Plugins\`.

`--pc F,G` does both. A FATX partition you do not name stays hidden, so that Windows never
offers to format it.

```
dualpart list                         the disks of this PC, and which are an Xbox's
dualpart show <disk>                  the partitions of an Xbox disk
dualpart add [options] <disk>         adds or repairs the PC's partition table
  --pc F,G                            also show these FATX partitions, to format them
  --mbr, --gpt                        instead of MBR up to 2 TB and G:, GPT above
  --backup <file>                     where to keep what was there
  --yes                               do not ask
dualpart restore [--yes] <disk> <file>  puts back what add replaced
```

## Watch out

- **FATXplorer asks "Remove Partitions" when it loads such a disk, and that is its default
  button. Press "Don't Remove Partitions".** If it happened: `dualpart add` writes the table
  again; the button does not delete files.
- While FATXplorer has the disk loaded, F: and G: are gone in Windows. They come back
  after "Close All".
- Changing the partitions with an Xbox tool (FATXplorer, XBPartitioner) removes the PC's
  table. Run `dualpart add` again.
- Do not create, delete or resize partitions of this disk in Windows' Disk Management or
  gparted. Formatting is fine.
- **Over 2 TB,** a partition that reaches the end of the disk has to become a little
  smaller. If it is FATX, its files are lost as soon as `add` writes, not only when it is
  formatted. dualpart says so before it asks.

## How it works

The Xbox's table (`****PARTINFO****`, 14 entries) fills sector 0 from the front, the PC's
(MBR) sits in its last 72 bytes. They share only the places of partitions 13 and 14, which
have to be free. The bytes that mark those two as "in use" belong to the first and third
MBR entry. Windows rewrites them in an entry it formats, so these two entries are the
Xbox's own partitions, with a type no PC knows, and F: and G: are the second and fourth.

More than two partitions after E:, or a disk over 2 TB, get a GPT: its header in sector 1,
its list right before X: (sector 0x3E0). The usual place from sector 2 on is the Xbox's:
it writes sectors 3, 4 and 8.

## Building

`cargo build --release`; no dependencies. `cargo test` tests the tables on made-up disks up
to 4 TB. macOS: it builds, but was never run.
