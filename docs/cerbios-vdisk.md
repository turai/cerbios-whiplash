# Cerbios v3.1.0 virtual disc (vdisk) internals

Reverse-engineered from Cerbios v3.0.0, addresses moved to v3.1.0 Beta (the
Hybrid image). Addresses are kernel virtual addresses; the kernel image is
loaded at 0x80010000 and its file offsets equal RVAs (`krnl.img` offset = addr - 0x80010000). The overlay is
loaded at 0x80067000 (kernel SizeOfImage, from the hidden section header).
Kernel import ordinals are standard xboxkrnl ordinals.

The vdisk is the same as in v3.0.0 (read path,
completion routine and its stack context, IOCTLs, mount buffer, 3 x 0x370-byte
slot table); only the addresses moved.

## Where things live

| What | Address | Notes |
|---|---|---|
| Device creation | overlay 0x8006A6D4 | IoCreateDevice(0x800126D0 driver, ext 0x30, `\Device\Virtual0\Image0`, type 7); links `\Device\CdRom1`, `\??\CdRom1:` |
| CdRom0 swap | overlay 0x8006A39D..0x8006A4CD | real drive renamed `\Device\RealCD0`; virtual can take `\??\CdRom0:` |
| DRIVER_OBJECT | kernel 0x800126D0 | dispatch table below |
| Slot array | 0x80048340 | 3 slots x 0x370 bytes (zeroed by overlay init) |

### Dispatch (DRIVER_OBJECT @ 0x800126D0)

| IRP_MJ | Handler |
|---|---|
| CREATE, CLOSE | 0x8002D26E |
| READ, WRITE | 0x8002D20B |
| FLUSH | 0x80036656 |
| DEVICE_CONTROL | 0x8002CAAF |
| everything else | 0x8001CAA5 (invalid request) |

### Device extension (0x30 bytes)

- `+0x1C` slot index (1..2 in practice)
- `+0x20` media type byte (copy of slot `+0x36E`)

## Slot struct (0x370 bytes, base 0x80048340 + idx*0x370)

| Offset | Meaning |
|---|---|
| +0x000 | u8 in use |
| +0x001 | u8 (checked on last close; triggers unmount 0x8002C9E4) |
| +0x004 | open reference count (interlocked) |
| +0x010 | number of parts |
| +0x018 | part[0..n], 0x128 bytes each (see below) |
| +0x268 | drive link name, up to 0x106 chars |
| +0x36E | media type: `'D'` DVD 2048B, `'d'` compressed DVD, `'M'` 4096B, `'H'` 512B |
| +0x36F | Redump flag: add 0x18300000 (game partition offset) to all reads |

### Part record (0x128 bytes, slot + 0x18 + i*0x128)

| Offset | Meaning |
|---|---|
| +0x00 | file HANDLE (0xFFFFFFFF = none) |
| +0x04 | FILE_OBJECT* (ObReferenceObjectByHandle) |
| +0x08 | u64 first sector of this part |
| +0x10 | u64 sector count |
| +0x20 | path, up to 0x106 chars |

## Read path

`0x8002D20B` → slot validate `0x8002C16A` → media `'d'`: `0x8002CC1F`
(compressed, ExAllocatePool + block helpers 0x8002C31F/0x8002C1AB/0x8002C275),
otherwise `0x8002CF1A`:

1. sector shift from media type (11/12/9), Redump offset if +0x36F;
2. for each part overlapping the request: reopen if flagged (`0x8002C100`),
   build a sub-IRP with IoBuildAsynchronousFsdRequest (ord 59) against the
   part's FILE_OBJECT, completion routine `0x8002CED3` merges results,
   IofCallDriver (ord 86);
3. returns STATUS_PENDING (0x103). Writes on `'D'` fail with 0xC000000D.

The dispatch marks the original IRP pending, but the completion context it
gives each sub-IRP is in its own stack frame (`lea -0x28(%ebp)`: {original
IRP, sub-IRPs left}), and it leaves that frame as soon as the IofCallDriver
calls return. It works only while the lower driver completes before returning.
A lower driver that completes later (netiso's reader thread) must copy the
two words and repoint the context (stack location +0x24 for this driver;
routine 0x8002CED3 at +0x20) while still inside its dispatch. A read
across the end of a split image's part is two sub-IRPs, and "left" is 2 before the
first is sent: two copies would never count down to 0, so the driver must finish
the first before it returns (plugins/fatfsd does both). A compressed image
(`'d'`) is not affected: its helper 0x8002C31F waits for each read. The routine
itself (0x8002CED3) is fine from any thread: it merges status, frees the
sub-IRP, drops the slot reference (0x8002CBAF) and completes the original
with IofCompleteRequest(irp, 1), returning STATUS_MORE_PROCESSING_REQUIRED.

## Mount interface: IOCTLs on the virtual device (0x8002CAAF)

| IoControlCode | Action |
|---|---|
| 0x0CE52B00 / 0x1EE7CD00 | probe, success |
| 0x0CE52B01 / 0x1EE7CD01 | unmount slot (0x8002CA86), then mount (0x8002C4DF) |
| 0x0CE52B02 / 0x1EE7CD02 | unmount slot |

Media `'D'`/`'d'` also get CD-ROM IOCTLs (0x24000, 0x24038, 0x2404C, 0x24080,
0x24800); others get disk IOCTLs (0x70000, 0x70014, 0x74004).

### Mount input buffer (0x8002C4DF)

| Offset | Meaning |
|---|---|
| +0x00 | u8 number of parts: the buffer has room for 8, but the mount loop stops at 2 (`0x8002C8E9`) |
| +0x01 | u8 media type (`'D'`, `'d'`, `'M'`, 0 → `'D'`, other → `'H'`) |
| +0x04 | ANSI_STRING part_path[8] (8 bytes each: u16 len, u16 max, char*) |
| +0x44 | ANSI_STRING drive link name (default from 0x800126B0) |

Per part, the mount opens the path (`0x8002C0B9`), queries its size
(NtQueryInformationFile, ord 211), and references the FILE_OBJECT
(ObReferenceObjectByHandle, ord 246, IoFileObjectType ord 71).

### Mounting while a disc is in use

- Unmount only marks the slot (+0x001) and removes the drive link. References
  (+0x004) are held per request, not per open file, and a marked slot refuses new
  ones, so it is not freed then: the next title start clears it.
- Mount takes the first slot of 1 and 2 that is not in use. So an image can be
  mounted over a running one once per boot; the new one is attached after the
  quick reboot.
- A mount that fails after taking its slot does not give it back until the
  reboot. Check the image before mounting it (`plugins/vdisk.h`).

## What a quick reboot starts

From overlay `0x8006B140`, the launch data page being `LaunchDataPage`
(`0x80047FC0`):

1. A page whose flags (+0x210) have bit 0 clear: its path (+0x008, 359
   characters used) is started, and the bit set, so once. A `;` in the path
   becomes `\`, and the folder before it D:. An empty path starts the dashboard.
   With type `0xFFFFFFFF` the page is freed and the title gets none.
2. Else `\Device\CdRom0\default.xbe`, a disc or a mounted image, if there is one.
3. Else the dashboard.

## Other notes

- Kernel exports 367..373 are empty; 374..378 are the stock debug-kernel MmDbg*
  exports. Cerbios exports no API of its own (see cerbios-sdk.md).
- Neither the stock nor the Cerbios kernel contains a NIC driver; only PHY
  helpers touch 0xFEF00000. Titles bring their own (XDK xnet).

## Plugins skipped after a reset or IGR (fixed)

2026-12-11 in xemu, and 2026-12-14 on hardware: after a reset or an IGR, every
plugin was skipped ("powered on with eject", boot flags 0x210). 0x10 is not an
eject but the kernel's short-animation flag (SMC scratch 0x04), set on every
warm reboot; Cerbios reads it at 0x8006B155 to skip the boot animation and disc
autostart. Cold boots show 0x208, a Cerbios recovery boot 0xA00. The loader now
skips plugins on 0x800 (recovery) or 0x40 (the kernel's tray eject) only.
