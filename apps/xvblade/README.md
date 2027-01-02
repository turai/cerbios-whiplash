# xvblade

Read-only disk server that exports every `*.iso` (and
`*.cci`) in a directory as its own device, for netiso on a Cerbios Xbox. Written from scratch
(no vblade code); std-only Rust.

It comes with **`xvbx`, a FAST XISO/CCI packer**: it packs, scrubs, splits, compresses
and extracts images ([below](#making-extracting-and-rebuilding-images)).

It speaks ATA over Ethernet (AoE v1) inside UDP datagrams (port 28842), so it
needs no privileges. A netiso.dll from before 2026-12-22 speaks raw Ethernet
and does not find it: update the plugins.

- A split XISO, `name.1.iso`, `name.2.iso`, ..., is exported as one image,
  `name.iso`. Numbers that are versions (`Game v1.1.iso`, `Game v1.2.iso`) are
  told apart: there the second file is an image of its own.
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

`xvbx` makes images smaller, splits them for the Xbox's disk, converts between
XISO and CCI (the compressed format Cerbios mounts, laid out as in
Team-Resurgent libCCI's FORMAT.md), and extracts, builds, checks and compares
them, one at a time or a whole directory.

It does what [Repackinator](https://github.com/Team-Resurgent/Repackinator)
does to images, only faster. Both on a Ryzen 9 9900X (24 threads) in tmpfs,
with the game partition of NFS Underground 2 (7 GB):

| | Repackinator 2.1.0 | xvbx |
|---|---|---|
| scrub, split XISO | 2.0 s | 0.5 s |
| scrub and trim, CCI | 37.2 s | 1.2 s |
| SHA-256 | 4.0 s | 2.7 s |

The scrubbed XISOs are the same, byte for byte. The 7.8 GB redump image goes
redump -> CCI -> files -> XISO -> CCI in 2.9 s, each step 0.4 to 1.0 s; a disk
slower than memory adds its own time. Not in xvbx: a window, a game
database, archives (zip, 7z, rar) and trainers.

```
xvbx x <image> [dir]                   extract (default dir: the image's name)
xvbx c [-s] [-m] <dir> [out]           build an image from a directory
xvbx r [-s] [-m] [-a|-z|-t] <image> [out]  rebuild an image
xvbx b [-s] [-m] [-a|-z|-t] [-c] [-f] [-g l|r|lr|rl] <dir> <out dir>
                                       rebuild every image in a directory
xvbx d <a> <b>                         compare the files of two images
xvbx i [-l] <image>                    title, region, sizes (-l: every file)
xvbx h <image>                         SHA-256

xvbx r game.iso game.cci               e.g. XISO or redump image -> CCI
xvbx r -m redump.iso Game/game.iso     e.g. a folder for the Xbox's disk
xvbx b -m -c redump/ xbox/             e.g. the same for a collection, as CCI
```

**What goes in and out**

- `<image>` is an XISO, a redump image (its game partition) or a CCI. Xbox 360
  games work too, see below.
  `name.1.iso` or `name.1.cci` opens a split set, and so does `name.iso` or
  `name.cci` when only the parts exist.
- `[out]` ending in `.cci` is written as CCI, anything else as an XISO.
  Default: `<name>.iso`, or `<name>.rebuilt.iso` for `r`.
- CCI: each sector is a separate LZ4 block, compressed on all cores. Every
  compressed sector is decoded again and compared before it is written; a
  sector that doesn't shrink below 2040 bytes is stored raw.

**What a rebuild keeps** (the video partition of a redump image always goes)

| | Files | Unused sectors |
|---|---|---|
| (default) | packed back to back | gone: the smallest XISO |
| `-t` trim | where they were | zeros, and cut after the last file |
| `-z` scrub | where they were | zeros |
| `-a` all | where they were | kept |

A packed image has its directory tables sorted anew. Building the extracted
files gives the same image, timestamp aside.

**For the Xbox's disk**

- `-s` splits the output for FATX, which holds no file of 4 GiB or more:
  `out.1.iso`, `out.2.iso`, or `out.1.cci`, `out.2.cci`, each up to 4080 MiB.
  An image that fits in one file stays `out.iso` or `out.cci`. An XISO's parts
  put back together are the unsplit image.
- With `-s` or `-m`, names are shortened to what FATX can hold: 42 characters,
  with `.1.iso`. The last `(...)`s go first, and `xvbx` says so.
- `-m` puts a mounter next to the image: a `default.xbe` with the game's title
  and picture that a dashboard starts like a game, and that starts the image
  in its folder. The game's `TitleImage.xbx` goes there too. It includes `-s`.
  It needs Cerbios. The files may be renamed, but keep one game to a folder.
  Source: [mounter/](mounter/).

**Xbox 360 games**

- `xvbx r -s -t game.iso` turns a redump image (XGD2 or XGD3) into a plain ISO
  of its game partition, in parts up to 4080 MiB: `name.1.iso`, `name.2.iso`.
- Use `-t`, `-z` or `-a`, which leave the files where they were. The default
  packs them anew, and no 360 game has been tried on a console that way.
- `-m` is refused: the mounter starts original Xbox games. Titles and regions
  are not read, so `-g r` puts 360 games under `Unknown`.

**A whole directory** (`b`)

- Finds images in subdirectories too and keeps those, or sorts the games into
  folders by first letter and region (`-g l`, `r`, `lr`, `rl`).
- `-c` makes CCIs. `-f` gives each game its own folder (`-m` always does).
- An image that is there already is skipped, so an interrupted run can go on.
  One that fails is listed at the end and the rest still get done.

**Checking**

- `d` compares file by file, wherever the files lie in the image, so an
  original can be checked against its packed, split or compressed copy. Either
  side may be a directory. The exit code is 1 if they differ.
- `h` hashes what a drive would hold: a split image joined, a CCI
  decompressed. For a redump image it is the hash of the file itself.

Files are cut into 8 MiB pieces and copied on all cores (`-j n` for fewer).
Copies between plain files use `copy_file_range` on Linux, so ZFS, btrfs and
XFS clone blocks instead of copying them.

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
