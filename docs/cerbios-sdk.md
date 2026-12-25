# Cerbios SDK (v3.1.0 Beta)

Plugin-facing knowledge of Cerbios internals. The header is
`module/cerbios.h` (also at `plugins/cerbios.h`); include it next to
`plugin.h`.

Cerbios exports no API: kernel exports 374..378 are the stock debug-kernel
`MmDbg*` ordinals (an earlier note in cerbios-vdisk.md calling 367..378
"Cerbios additions" was wrong; 367..373 are empty). So the SDK is fixed
addresses, and they move between builds.

## Builds

`cerbios_builds[]` holds the addresses of each known build. Only the latest
release is kept: a new build is added next to the old one, and the old row
(and anything that only works on it) is removed once the new one works on
hardware. `cerbios_build()`
returns the running one, found by the overlay's "Welcome to Cerbios v..."
string, or NULL: then do nothing. `CerbiosConfig`, `CerbiosBootFlags`,
`CerbiosTitleId`, `CerbiosCpuHz` and `CerbiosSetFan` go through it. The
plugin loader loads nothing on an unknown build, and `cerbios-pack` refuses
one.

Addresses in these docs are for 3.1.0 Beta (the Hybrid image).

### Adding a build

Unpack the new image with `packer cerbios-unpack`, find each address by
matching the code around it in a known build, check that the functions the
SDK relies on are unchanged (the vdisk read path, the completion routine, the
title-start target, SetFan, the ini key offsets), and add the row to
`cerbios_builds[]`.

Porting notes, 3.0.0 to 3.1.0: the kernel's code moved by small amounts (e.g. -0x2D, -0x3C,
-0x320), data by -0xF0..-0x120, overlay functions by +0x200..+0x560. vdisk,
the completion routine and its stack context, SetFan, the title-start path
and the CERB config layout are unchanged; 3.1.0 appends XTALFREQ at config
0x10A. The free gap after STICKY shrank from 0x150 to 0x3C bytes, and 3.0.0's
gap address is the IDE PRD table in 3.1.0.

### What survives a quick reboot

Measured on a 1.6 with 3.1.0 (markers written, quick reboot, read back):

- kept: the kernel image's code (`.text`, `KDCODE`) and `STICKY`. So the
  build's `gap` (STICKY tail) and `code_gap` (KDCODE tail, 0x1C bytes) can
  carry data and code across a reboot, and **a patch to kernel code stays in
  place after the reboot**: a jump into plugin memory then points at stale
  memory until the plugin is loaded again. Jump to code in `code_gap` instead
  and let it check a pointer that is cleared each boot (crashlog does this).
- gone: `INIT` is unmapped (reading it faults); a plugin is loaded at another
  address and its old memory is not kept.
- `gap` word 0 is zeroed by the plugin loader at the start of every boot.
- every game launch and IGR is a quick reboot. xemu 0.8.140 does one too: a
  plugin thread calling `HalReturnToFirmware(HalQuickRebootRoutine)` in the
  dashboard is enough to test it.

## What the header gives you

- `CerbiosConfig`: the parsed `cerbios.ini` (all 40 keys; 41 with 3.1.0's
  XTALFREQ) at the start of kernel `.data` (0x800420C0). The 2BL fills it with the ROM's CERB defaults
  (`config.bin`), then the overlay's ini parser overwrites what the ini sets.
- `CerbiosCpuHz`: measured CPU clock.
- `CerbiosSetFan(percent)`: the fan routine (see fanquiet).
- vdisk: device name, IOCTL codes, `CERBIOS_VDISK_MOUNT` buffer layout, media
  types, slot table address (details in cerbios-vdisk.md).

## ini key map

From the parser at overlay 0x80067EF9. Offsets are into
`CERBIOS_CONFIG`.

| Key | Off | Type |
|---|---|---|
| AVCHECK | 0x006 | bool |
| DEBUG | 0x007 | bool |
| DRIVESETUP | 0x008 | u8 |
| DASHPATH, DASHPATH1 | 0x009 | char[100] |
| BOOTANIMPATH | 0x06D | char[100] |
| FRONTLED | 0x0D1 | char[4] (exactly 4 chars) |
| OVERRIDEFAN | 0x0D6 | bool |
| FANSPEED | 0x0D7 | u8 percent |
| UDMAMODEMASTER / SLAVE | 0x0D8 / 0x0D9 | u8 |
| FORCE480P, FORCEVGA, FORCEFFILTER | 0x0DA..0x0DC | bool |
| INAPPLCDENABLE | 0x0DD | bool |
| LCDI2CADDR, LCDPROTO, LCDBUS | 0x0DE..0x0E0 | u8 |
| RTCENABLE, BLOCKDASHUPDATE, XONLINEDASHREDIR, RESETONEJECT, ADVCPUSUPPORT, DISABLELIMITMEM, APPLYTITLEPATCHES, READONLYC, ENABLESCREENSHOTS | 0x0E1..0x0E9 | bool |
| SCREENSHOTHDD, SCREENSHOTPART | 0x0EA, 0x0EB | u8 |
| OVERCLOCKING | 0x0EC | bool |
| CPUMPLLCOEFF, NVPLLCOEFF | 0x0ED, 0x0F1 | u32 (unaligned) |
| TUDATAREDIR, TUDATAREDIRHDD, TUDATAREDIRPART | 0x0F5..0x0F7 | bool, u8, u8 |
| IGRMASTERPORT | 0x0F8 | u8 |
| IGRDASH, IGRGAME, IGRFULL, IGRSHUTDOWN, IGRCYCLE, IGRSCREEN | 0x0F9..0x103 | u16 button combos |
| XTALFREQ (new in 3.1.0) | 0x10A | u8: 0 auto, 1 16.66 MHz, 2 13.5 MHz |

The parser skips keys it does not know (the compare chain ends in a jump to
the next line; seen in 3.0.0, 3.1.0's parser is laid out differently and not
re-checked for this), so plugins can add their own keys to `cerbios.ini`;
fanquiet reads `OCFANBOOST`.

## Overlay function index

Identified so far:

| Address | What |
|---|---|
| 0x800671C0 | loads xbdm (debug monitor) from disk into MmDbg memory |
| 0x8006736A | banner, FscSetCacheSize |
| 0x800673E5 | CPU/board query used by the fan and clock code |
| 0x8006752B | measure CPU clock (PCI), result -> CerbiosCpuHz |
| 0x80067636 | SetFan(percent) |
| 0x80067B4C | upper-case/trim a value string |
| 0x80067B97 | parse button combo -> u16 |
| 0x80067C9D | parse bool ("TRUE"/"FALSE") |
| 0x80067D7B | DVD path aliases (D:\, DVD-ROM:\, \Device\CdRom0\) |
| 0x80067E46 | read cerbios.ini |
| 0x80067EF9 | ini parser (key compare chain) |
| 0x8006917C, 0x80069403 | XBE `.text` / D3D scanning (FPS counter, title patches) |
| 0x800695CB | in-game LCD: "CPU:", "FPS:", "MEM:", LCD-E:/LCD-F: links |
| 0x8006917C | (called at title start when INAPPLCDENABLE or ENABLESCREENSHOTS) scans the XBE's D3D for the present/swap functions and patches them to the kernel stubs at 0x8001F258..0x8001F2B0 |
| kernel 0x80016828 | per presented frame: accumulates µs in 0x80043168 and frames in 0x80043170; after 1 s publishes the count to 0x8004316C (FPS) and resets |
| kernel 0x800171BF | reads and clears 0x8004316C (the in-app LCD's FPS) |
| 0x80069A7A | overlay init (phase 0) |
| 0x80069D26 | reboot paths (HalReturnToFirmware, SMC scratch), DRIVESETUP |
| 0x8006A04B | FATX F:/G: devices ("XBOX F", "XBOX G") |
| 0x8006A3C7 | phase-1 CdRom setup (runs during disk driver init; too early for file I/O) |
| 0x8006A4FB, 0x8006A6D4 | CdRom0 swap, `\Device\Virtual0\Image0` |
| 0x8006AA27 | title launch patches (XONLINEDASHREDIR, RESETONEJECT, DISABLELIMITMEM) |
| 0x8006AFFF | dashboard / recovery XBE launch |
| 0x8006B140 | boot animation / default.xbe, tray state |

Full generated list: `docs/cerbios-overlay-index.txt`.
