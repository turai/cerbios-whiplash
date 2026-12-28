# xvblade

Read-only disk server that exports every `*.iso` (and
`*.cci`) in a directory as its own device, for netiso on a Cerbios Xbox. Written from scratch
(no vblade code); std-only Rust.

It comes with **`xvbx`, a FAST XISO/CCI packer**: it extracts, builds and rebuilds
images ([below](#making-extracting-and-rebuilding-images)).

It speaks ATA over Ethernet (AoE v1) inside UDP datagrams (port 28842), so it
needs no privileges. A netiso.dll from before 2026-12-22 speaks raw Ethernet
and does not find it: update the plugins.

- CCI images are exported too: `name.cci`, or a split set `name.1.cci`,
  `name.2.cci`, ... as one image `name.cci`. They are decompressed as they
  are read (in the reader threads, a 256 KiB chunk at a time), so the Xbox
  sees the XISO inside and netiso needs nothing new. A CCI that is still
  being copied in, or a split set with a part missing, is listed with 0
  sectors until it is whole. `xvbx` (below) makes them.
- Image n is AoE `e<shelf + n/255>.<n%255>`, numbered in file-name order at
  start. While the server runs an image keeps its number: a new file gets the
  next one, a removed file leaves a gap (a game reading e0.1 must not end up
  on another image because a file was copied in).
- The AoE config string of each target is its file name, so one broadcast
  config query (`major 0xFFFF, minor 0xFF, ccmd 0`) lists all images. ccmd 1/2
  (exact / prefix match) select by name. With `\0<first, 4 hex><count, 4 hex>` as
  its string the ccmd 0 query asks for one page of the list, as the console's
  network chip cannot hold hundreds of answers at once; each answer's string is
  then `<file name>\0<title>\0<title id>\0<its place, 4 hex><images, 4 hex>`,
  title and id empty when not known. Once the game's title is known the
  string becomes `<file name>\0<title>\0<title id>`: the title (UTF-8) and id
  (8 hex digits) from `default.xbe`'s certificate. Clients that read up to the
  first NUL see only the name; matching is always on the name. Four threads
  read the titles in the background after a scan (XISO, CCI and redump game
  partitions); an image whose `default.xbe` has no title keeps the plain name.
- ATA: READ SECTORS (0x20), READ SECTORS EXT (0x24), IDENTIFY (0xEC), FLUSH
  (no-op). Writes are aborted. 512-byte sectors; at MTU 1500 a frame carries 2.
- The directory is rescanned when its mtime changes (checked on config queries,
  e.g. when the Xbox boots or lists images). An image that grows (still being
  copied in), is copied in again or is rewritten in place is picked up as the
  new file: redump images all have the same size, so a file is recognised by
  its inode and modification time, not its size.

## Over UDP

- A datagram holds an AoE message from the AoE header on (what follows the
  Ethernet header in an AoE frame). Answers go to the
  address and port the request came from. An ATA read is 2 sectors at most.
- Command 0xF0 is a read by bytes, up to 1304 in a datagram (the most
  the Xbox's own network stack takes) where whole sectors fit 1024: after the 10-byte AoE header, the request has 2 zero
  bytes, the length (2 bytes) and the offset (8); the answer has an error byte
  (0: none), a zero byte, the length and the data. A config reply with
  firmware version 2 or more announces it.
- A config query sent to 255.255.255.255 finds the servers on the network. It does not reach a container on a bridge network:
  publish the port and give the client the server's address.
- Only private, link-local and loopback client addresses are answered.

## How reads are served

- Images are read in 256 KiB chunks, aligned so that a chunk never spans two
  ZFS records. The last 64 chunks (16 MiB) stay in memory.
- The network thread never waits for the disk. A request whose chunk isn't in
  memory is parked, and one of the reader threads (one per core, 4 to
  16) answers it when the chunk arrives. Requests a client is waiting for are read before read-ahead.
- When a client's requests move on to the next chunk, the following 4 chunks
  (1 MiB) are read ahead. At most 2 readers do read-ahead at once, so a slow
  disk never leaves a waiting request without a reader.
- Resends: a resend arriving while its chunk is still being read joins that
  read instead of being queued again. A resend arriving within 20 ms of the
  original gets no answer, since the first answer is still on its way (wifi
  bridges sometimes hold a request until the next frame pushes it through).
  Later resends are answered.

`-t` prints a line every 10 s while requests come in:

- requests and MB/s, and how busy the network thread was
- disk reads: the count, the total time, how many were read-ahead, and how
  many read-ahead chunks were used versus evicted without being used
- requests that waited for the disk (average and worst wait), and resends
  that joined a read in progress
- repeated reads, by how long after the first copy they arrived, and how many
  were left unanswered. Repeats that arrive together with the first mean the
  network held the first one. Repeats about one client timeout later mean an
  answer was lost or late.

```
xvblade -d /srv/xbox/iso [-p 28842] [-s 0] [-v] [-t]  # UDP; -t: stats every 10 s
```

## Making, extracting and rebuilding images

`xvbx` extracts an image, builds one from a directory, or rebuilds one with
the files packed tightly, as XISO or as CCI (the compressed format Cerbios
mounts, laid out as in Team-Resurgent libCCI's FORMAT.md):

At the time of writing it is the fastest tool for this. On a Ryzen 9 9900X
(24 threads), NFS Underground 2 (7.8 GB redump) goes redump -> CCI -> files ->
XISO -> CCI in about 2.9 s on tmpfs and about 5 s on a 2x NVMe RAID0 (ext4,
synced to disk, source read cold): each step takes 0.4-1.6 s.

```
xvbx x [-j n] <image> [dir]          extract (default dir: the image's name)
xvbx c [-j n] [-s] <dir> [out]       build an image from a directory
xvbx r [-j n] [-s] [-a] <image> [out] rebuild: files only, packed tightly
xvbx r game.iso game.cci             e.g. XISO or redump image -> CCI
xvbx r -s redump.iso game.iso        e.g. split XISO for the Xbox's disk
```

- `<image>` is an XISO, a redump image (its game partition) or a CCI.
  `name.1.iso` or `name.1.cci` opens a split set, and so does `name.iso` or
  `name.cci` when only the parts exist.
- `[out]` ending in `.cci` is written as CCI, anything else as an XISO.
  Default: `<name>.iso`, or `<name>.rebuilt.iso` for `r`.
- `-s` splits the output for FATX, which holds no file of 4 GiB or more:
  `out.1.iso`, `out.2.iso`, or `out.1.cci`, `out.2.cci`. An image that fits in
  one file stays `out.iso` or `out.cci`. An XISO is cut every 4080 MiB; the
  parts put back together are the unsplit image. Split XISOs are for the
  Xbox's own disk: xvblade does not join them.
- A rebuilt image holds the volume descriptor, the directory tables (balanced
  trees, sorted case-insensitively) and the files back to back: padding,
  unused sectors and the video partition are gone. Building the extracted
  files gives the same image, timestamp aside.
- `r -a` repacks nothing: it copies the game partition as is, every sector
  where it was (for an exact XISO or CCI of the disc; a redump image still
  loses its video partition).
- CCI: each sector is a separate LZ4 block, compressed on all cores. Every
  compressed sector is decoded again and compared before it is written; a
  sector that doesn't shrink below 2040 bytes is stored raw.
- Files are cut into 8 MiB pieces and copied on all cores (`-j`). Copies
  between plain files use `copy_file_range` on Linux, so ZFS, btrfs and XFS clone
  blocks instead of copying them.

## Installing

Meant for a NAS or another always-on box on the same network as the Xbox.
The project's releases have it built for Linux (static, x64 and arm64),
Windows (x64, arm64) and macOS (arm64); `cargo build --release` works on each.
The packages below are for Linux and add a service.

**TODO:** Windows and macOS. They build, but have not been tested with a
console yet.

Debian / Ubuntu (builds a .deb in the parent directory):

```
sudo apt install build-essential debhelper cargo rustc
dpkg-buildpackage -us -uc -b
sudo apt install ../xvblade_0.1.0_*.deb
```

Arch:

```
cd packaging/arch
makepkg -si
```

Both install `/etc/xvblade.conf` and `xvblade.service`. Set the ISO
directory in the config, then `sudo systemctl enable --now xvblade`.
The service runs as a throwaway user, so the ISO
files must be world-readable.
Let UDP port 28842 in through the firewall (`openFirewall` below).

NixOS:

```nix
inputs.xvblade.url = "path:/path/to/xvblade";
# in the system modules:
imports = [ inputs.xvblade.nixosModules.default ];
services.xvblade = { enable = true; isoDir = "/srv/xbox/iso"; openFirewall = true; };
```
