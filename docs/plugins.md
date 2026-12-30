# Cerbios plugins

A dashlaunch-style plugin loader for Cerbios. The ROM carries a small
relocatable loader; plugins are DLLs on the hard drive, so changing a plugin
means copying a file and rebooting, not reflashing.

## Using it

1. Build the ROM: `module/build.sh`, then `cerbios-unpack` your BIOS, copy
   `module/build/module.sys` into the unpacked directory and `cerbios-pack`.
2. Put plugins in `E:\Cerbios\Plugins\` (`\Device\Harddisk0\Partition1\plugins`).
   They load in file name order (`00-foo.dll`, `10-bar.dll`, ...). Other
   files are ignored.
3. Plugins load on every kernel init: cold boot and every title launch
   (a quick reboot re-initialises the kernel and drops all plugin memory).
4. Plugin settings ("KEY = value" lines) go in `E:\Cerbios\Plugins\plugins.ini`.
   `cerbios.ini` is read first and still works, but Cerbios rewrites it when
   its settings are saved and drops every key it does not know (seen on .19,
   2026-12-16). A key in `plugins.ini` overrides the same key in `cerbios.ini`.
   Plugins read both through `plugins/ini.h`.

Recovery:
- A Cerbios recovery boot skips all plugins (boot flag 0x800; works without a
  DVD drive): power on with the eject button, or, under PrometheOS (which
  catches eject itself), use its safe mode boot. An IGR or other warm reboot
  loads plugins as usual (it sets 0x10, the kernel's short-animation flag,
  which the loader took for eject until 2026-12-14).
- On a console with a DVD drive (DriveSetup = 0), booting with the tray open
  also skips them.
- Every title start writes `E:\Cerbios\loader.log` with what the loader saw
  and did.
- If a boot dies while plugins are loading, `E:\Cerbios\Plugins\.loading` is left
  behind and the next boot skips plugins once (and removes the flag).
- A plugin that hangs the console later (inside a game) is not caught by the
  `.loading` flag: power off, boot into recovery (eject power-on, or
  PrometheOS's safe mode), then delete or rename the plugin over FTP.

## Writing a plugin

See `plugins/plugin.h` (the ABI) and `plugins/ledtest/` (sample). Build with
`plugins/build.sh` (RXDK toolchain; every `plugins/<name>/*.c` becomes
`plugins/build/<name>.dll`). Optional extra flags: `plugins/<name>/cflags`
for the whole plugin, `<file>.cflags` for one file. Outside code built in
(voicepad's CELT, from a git submodule) is listed in a `plugins/<name>/*.lib`
file: its first line that is not a `#` comment holds the flags, the other
lines the sources, relative to the plugin's directory.

- PE32 DLL, i386, with base relocations (`/dll /dynamicbase`).
- Kernel imports from `xboxkrnl.exe` by ordinal: include
  `<xboxkrnl/xboxkrnl.h>` and link RXDK `libkernel.lib`. No other DLLs, no C
  runtime (freestanding).
- Entry point: `NTSTATUS __stdcall PluginEntry(const PLUGIN_INFO *info)`,
  called at title start (before every XBE, the dashboard included), at
  passive level with the hard disk mounted. Cerbios has already set the fan
  for this title by then; the XBE is not loaded yet.
  Return a failure status to be unloaded (only if nothing was hooked yet).
- `info->patch_branch(site, target)` redirects an `e8`/`e9` call/jmp and
  returns the old target; `info->patch_bytes` writes kernel code
  (CR0.WP and interrupts handled). `info->kexport(ord)` resolves kernel
  exports, including ones `libkernel.lib` does not declare.
- Long-running work goes in a system thread (`PsCreateSystemThreadEx`).
- A log: include `plugins/note.h`, call `note_open(info, false)` first in
  `PluginEntry`, then `note("text %s %u %08x", ...)` writes a line to
  `E:\Cerbios\<the DLL's name>.log` and to DbgPrint. The code is in the loader,
  once for all plugins. With a loader from before 2026-12-30 `note()` does
  nothing. A log longer than 64 KB becomes `<name>-old.log` at the next title
  start.
- Code that must run once the XBE is loaded (before its entry point) uses
  `plugins/titlehook.h`: `titlehook_install(info, callback)`. Any number of
  plugins share Cerbios' title-start site (`title_patch_site`): the first
  replaces it with a call to its hook, which still runs Cerbios' own
  APPLYTITLEPATCHES list; each later one redirects that call to its own hook
  and calls the earlier one first. Callbacks run in plugin load order.

## How it is wired

Addresses are in `cerbios_builds[]` (`plugins/cerbios.h`; below for 3.1.0 Beta);
`cerbios-pack` picks the row by the overlay's version string.

| Step | Address |
|---|---|
| Kernel MM init calls the overlay init (`e8`, redirected by `cerbios-pack`) | `0x80023ECE` |
| Loader stub (`module/modload.S`, 216 bytes) in the overlay slack | `0x8006C4A0` |
| Stub: overlay init, MmAllocateContiguousMemory, the kernel's LZX decoder (call at), relocate, call | `0x80023CEB` |
| Module entry hooks the title-start vdisk call | `0x8006796C` (`call 0x8006A6D4`) |
| Title start: plugin scan, then the call (through any plugin hook on the same site) | passive level, disk mounted |

On a cold boot Cerbios then sets up the DVD drive and the hard disk's UDMA mode
by writing the drives' registers itself, without looking whether the disk
driver has a request running. The plugins are loaded by then, so a plugin
thread using the disk at that moment (a line in its log is enough) ended the
boot with error 08 "No hard drive found" or 11 "No DVD drive found". The loader
redirects the `KfRaiseIrql` call in front of both (`0x8005928F`, `0x800593A7`,
`disk_setup_raise`) to one that returns with the disk idle. That code is in
`INIT`, which a quick reboot has unmapped (and does not run): the loader checks
the address first.

An earlier version hooked the disk driver init (3.0.0 `0x80059746`); files are
not reachable there yet, and on quick reboots the file access hung the console.

### The plugins' memory

The plugins' images lie back to back, not a page each, in one row of pages at
the top of the free contiguous memory. The loader reads all files first, so it
knows how much they need, takes the row, and takes it again page by page: a
plugin whose entry fails gives its part to the next one, and the pages left
over at the end are freed. The PE headers and the relocation table get no
memory: `info->base` is where the file's address 0 would be, and nothing of the
plugin is there. Compared with a page-aligned allocation for each plugin, this,
the shared log and the smaller loader save 96 KB with 16 plugins (measured in
xemu).

The loader itself takes two pages for the time the title runs.

### Contiguous memory above 64 MB

The kernel hands out contiguous memory, the kind the GPU needs, only below
64 MB, on a 128 MB console too (`mov ecx, 0x3FDF` in
`MmAllocateContiguousMemoryEx`). On a console with more than 64 MB the loader
adds a way to ask for the rest: a request whose lowest address is 64 MB or more,
which could never succeed before, gets memory from there.
`high_memory()` in `plugins/highmem.h` makes one, and returns NULL on 64 MB or
with an older loader.

- Every other request is treated as before. Raising the limit for all of them
  would break Halo: its D3D (1.0.3925) lets the GPU reach 64 MB only, but it asks
  for memory anywhere.
- The code goes into 16 unused bytes after the kernel's `.text` (`text_gap`),
  called from `contiguous_limit`. Both survive a quick reboot, and nothing in
  them points into the loader.
- The `mov` stays as it is: `needforenhance2` and Halo 2's 720p patch look for it.

`gpu.dll` takes its memory there, so the overlay's 3D menu fits in games that
fill the first 64 MB. In a title whose graphics objects end at 64 MB (Halo) it
raises the limit of one that D3D makes and never uses (handle 0xB), draws
through that, and puts it back after each frame.

### The retail dashboard's code-segment limit

The MS dashboard (xboxdash.xbe 0x72902) looks at the kernel's last PE section
and, if it is named `INIT`, swaps the kernel code descriptor (GDT[1]) for one
limited to the start of INIT (measured 0x80049FFF on 3.0.0: the end of the
page INIT starts in; 0x80048FFF on 3.1.0 by the same rule). From then on, any
code above that address, including every plugin image, raises a general
protection fault as soon as CS is reloaded. Plugin threads, DPCs and hooks then die on the
dashboard (bugcheck 0x1E at the call site), while other titles are fine. After
loading plugins the loader renames the section to `INIt`, so the check fails
and CS stays flat. Nothing else looks the section up by name.

## Tests

`module/test/run.sh` runs the real loader (`loader.c`) under `qemu-i386`
against a fake kernel export table at 0x80010000 and a host directory as E:.
It covers load order, relocation, import resolution, the plugins' places in
memory, a log that is too long, a broken DLL, tray skip, the `.loading` flag,
the contiguous memory limit and a missing plugin directory.

## Plugins in this repo

The overview with links is in the [top-level README](../README.md#plugins).
The wiring of each one:

| Plugin | What it does |
|---|---|
| `ledtest` | Flashes the front LED red/green for 20 s after each boot (load test). |
| `fanquiet` | With `OCFANBOOST = false` in `E:\Cerbios\Plugins\plugins.ini`: stops Cerbios from forcing 40/60% fan when the CPU is overclocked (> 733 MHz) and the fan is on automatic. Patches the overclock branch of Cerbios' SetFan (overlay `0x80067644`, `jbe` -> `jmp`) and re-applies the configured setting. The SMC keeps the boosted speed when switched back to automatic, so for automatic it first sets `FANIDLE` percent (default 20) manually, then hands back to automatic. Writes `E:\Cerbios\fanquiet.log`. Without the key it unloads and changes nothing. Checks the code bytes first and refuses other Cerbios builds. |
| `titlepatch` | Applies game patches from `E:\Cerbios\titlepatches.txt` at title start: after the XBE is loaded, before its entry point (through `titlehook.h` on Cerbios' title-start code at overlay `0x80067AF6`; Cerbios' own APPLYTITLEPATCHES list still runs). Works for ISO/vdisk games, nothing on disk changes. Line format: `TITLEID address original : patch`, address as memory address or `f<offset>` (XBE file offset). Patches apply only where the original bytes match, and are written with write protection lifted (read-only sections such as most games' `.text`). `jmp2tp.py PATCH.jmp GAME` (in the plugin's folder; GAME is `default.xbe`, an ISO or a CCI) converts `.jmp` patches: it keeps the options the JMP enables (`--list` shows them, `--on N`/`--off N` choose), checks the JMP's title id and XBE CRC against the game, takes the original bytes from it, and leaves out header edits, which the kernel reads before titlepatch runs. Sections loaded later by the game (XeLoadSection) are not covered yet. |
| `titleoverlay` | Serves a title's disc files from `E:\Cerbios\titleoverlay\<TITLEID>\` (same folder layout as the disc). Hooks four kernel exports with a jump at their entry and a trampoline for the copied prologue: IoCreateFile (66: every open, including the kernel's own `default.xbe` load, so the XBE can be replaced), NtQueryFullAttributesFile (210: GetFileAttributes), NtQueryDirectoryFile (207: FileDirectoryInformation listings get the disc's entries, with replaced files' sizes, then the overlay's new ones) and NtClose (187: drops the overlay handle paired with a listed disc folder). Disc paths are `\Device\CdRom0\...`, and `D:\...` (absolute or relative to XAPI's DOS devices handle) only while D: links to `\Device\CdRom0`, so the dashboard's own D: is left alone. The title is the certificate title id of the disc's `default.xbe`, read on its first open (Cerbios' title id is not set yet when the kernel loads the XBE). Only opens for reading (FILE_OPEN, no write access) are redirected; a failed HDD open falls back to the disc. Optional `names.txt` maps disc paths to short HDD names (FATX: 42 characters). Jumps are taken out at shutdown (a quick reboot keeps kernel code). Log: `E:\Cerbios\titleoverlay.log`, started afresh by a title that has an overlay. |
| `crashlog` | On a bugcheck: saves code, parameters, caller, cr2, esp, the title id and 4 stack words in the STICKY gap, makes the system able to wait again (no DPC active, IRQL passive, interrupts on) and quick-reboots; the next boot writes `E:\Cerbios\crash.log`. With `netcore` loaded the log also goes onto the LAN ("crashlog frame" below; `apps/netstats/listen.py` prints and saves it): live from the handler, before the reboot, and again 5 times, 1 s apart, from the next boot once a client brings the NIC up. KeBugCheckEx jumps to a 21-byte trampoline in the KDCODE slack, which calls crashlog only while gap word 0 holds its handler (the loader clears it every boot), so the kernel patch is safe after reboots. |
| `netcore` | The shared network layer (`plugins/netcore/netcore.h`). Owns the NIC (`nic_mcpx.c`), the title's virtual NIC (`vnic.c`, docs/nic-trap.md) and the `KeConnectInterrupt` hook (ordinal 98: a title's NIC interrupt is recorded for the virtual NIC while netcore drives the chip). Creates `\Device\NetCore`, whose device extension points to a versioned function table; clients include `plugins/netcore/client.h` (header-only: `netcore_attach()` plus `nic_*` calls; one file defines `NETCORE_CLIENT_IMPLEMENTATION`), which finds it with `ObReferenceObjectByName`. The NIC comes up only when a client calls `init`. It also gives the console an IPv4 address (`ip.c`, `address.c`): `NETCORE_IP` (with `NETCORE_MASK`, `NETCORE_GATEWAY`) from plugins.ini, else DHCP, asking first for the last address (kept in `E:\Cerbios\netcore.ip`), else a link-local one. The title's own DHCP answers are watched and its address is used once it has one; a title giving its address back makes netcore ask again. netcore answers ARP for the address and renews the lease from a client's idle thread (`ip_service`). One client can claim a UDP port: datagrams to it stay in the ring for its `udp_recv`, everything else goes to the title. Version 2 of the table: every plugin that uses netcore (crashlog, netiso, netstats, usbpad) must be from the same build or later. Counts bytes and frames each way (`NIC_STATS`). Must sort before its clients (`netcore.dll` < `netiso.dll`). |
| `netiso` | Boots ISOs from the network: AoE messages in UDP, port 28842 (server: `apps/xvblade`, found by broadcast, or at `NETISO_SERVER = a.b.c.d` in plugins.ini, which may be on another network). Needs `netcore.dll` (unloads with a log line without it). Put the image name in `E:\Cerbios\netiso.txt`; at the next boot it is mounted on `\Device\CdRom0` through Cerbios' vdisk (as Hermes does) and the file is deleted. Provides `\Device\NetIso0\<name>` and IOCTLs `0x4E490001` (list images) and `0x4E490002` (the same, `<title id, 8 hex><title>;<file>` where xvblade knows the game, else `00000000<file>`; the overlay's NETWORK tab). The list is fetched 32 images at a time; an xvblade from before 2026-12-23 sends it all at once, and then part of a list of hundreds is lost (512 at most). Games with their own networking (system link, XNetStartup) run on netcore's virtual NIC and get every received frame that is not netiso's. On UIX Lite 0.6.261204's dashboard (`dash.c`, checked byte by byte, any other dashboard is left alone) it adds `theConfig.NetIsoList()` (the server's images, `a\|b`, an image whose game xvblade knows as `<title>;<file>`; returns at once with the list a low-priority thread fetched when the dashboard started or after the previous call, so the dashboard never waits ~1 s for the server) and `theConfig.NetIsoMount(name)` (mount, then quick reboot) to the dashboard's script functions: once the XBE is loaded (`titlehook.h`) the dashboard's function-table getter (`0x3a490`, UIX's `jmp 0x1fe430`) is redirected to netiso, which calls UIX's builder and returns a copy with its two entries added. `apps/uixlite` makes the Launcher use them. |
| `usbpad` | Other USB gamepads as original Xbox controllers. The title's own USB stack never touches the real controller: the USB0 register page (`0xFED00000`) is trapped (`plugins/mmiotrap.h`, shared with netcore's virtual NIC: the 4 MB page at `0xFEC00000` split into 4 KB pages, the trapped page not present, accesses decoded in a `#PF` hook and emulated; the decoder also takes `and`/`or` into a register, which RXDK-built XBEs such as netbrowse use) and answered by a virtual OHCI (`vohci.c`) that runs the title's schedule, 1 ms a frame from a timer DPC, and calls the title's USB interrupt (recorded by a `KeConnectInterrupt` hook, chained after netcore's when both are loaded) from a DPC at its IRQL. A TD retired with an error flushes the done queue at once, as on real OHCI (the XDK driver's cleanup depends on it). Each root port with a pad shows an original controller: a 3-port hub with the gamepad (045e:0202, XID) on its port 1. Meanwhile `host.c` drives the real controller through an alias page. It leaves the bus alone until the title connects its USB interrupt (a Hunter set up while the XBE was still loading dropped off its port, and the hard disk stopped answering with it: error 08), then enumerates hubs and devices from a thread and polls each pad's interrupt endpoint at its own interval from the DPC. XID pads get the XID descriptor and capability requests a console sends (the OG Hunter, ffff:ffff, re-enumerated every ~10 s without them). The pad on root port N is the title's player on root port N; the front ports are root ports 3, 4, 1, 2, and the log and player lights go by front port. `pads.c` turns reports into the XID report: original pads pass through (rumble too); 360 pads (class FF/5D/01: buttons, triggers, sticks, rumble, ring light per player); DualShock 4 (054c:05c4, 09cc; the Hunter 360 dongle comes up as one on the Xbox: Cross A, Circle B, Square X, Triangle Y, Share Back, Options Start, analog triggers, rumble, light bar per player); and the same dongle's other mode, ShanWan "Android GamePad" (2563:0526, HID report 7, as it comes up on a PC; not seen on the Xbox; no rumble). Xbox One and Series pads (class FF/47/D0, GIP as Linux's xpad: power-on, light and "authentication done" packets (with the power-on alone a Series pad never announced its headset), input 20, Guide 07 acknowledged, rumble 09). Such a pad turns itself off when the bus goes quiet and only its Xbox button brings it back, so at a reboot `host_stop` leaves the controller operational on an empty HCCA in a page kept over the reboot (`MmPersistContiguousMemory`) and the next `host_start` takes over without a reset; at a cold boot a pad that stays silent after power-on gets its root port suspended and resumed (up to 3 times), which turns it on; a root port that does not answer is tried again (10 times); the first GIP packets each way go to the log. LB/L1 is White, RB/R1 Black; face buttons are 0 or 0xFF. With a Pico W Modxo running btpad, Bluetooth pads come in as players 1-4 (testing, not yet stable: the DualSense and the Xbox Series pad work on hardware) (modxo/README.md; settings `USBPAD_BTIDLE`, `USBPAD_RUMBLE`, `USBPAD_BTFAKE` in plugins.ini). For every pad: `USBPAD_POLL1MS = True` has the title poll the pads every 1 ms instead of 4; `USBPAD_DEADZONE` and `USBPAD_ANTIDEADZONE` (percent) shape both sticks radially (with 1 to 4 after the name: one front port's, over the one for all): below the dead zone a stick is centred, past it the distance is rescaled to start at the anti-dead zone (to skip the game's own dead zone) and reach full at full. `USBPAD_LIGHT` (numbered per port the same way) is a DualSense's light bar: 1 to 16, a hue every 22.5 degrees from red, or 0 for the player's own color; over Bluetooth it goes through the mailbox's LIGHT ports, which an older Modxo ignores. With neither zone set, 8-bit pads keep the fixed ~6% dead zone and other pads are untouched. `tab.c` is the overlay's CONTROLLERS tab (pairing, Black held 2 s on that row to forget every paired pad and pair again, or on the Port row to forget only the Bluetooth pad there, battery, these zones, voicepad's levels and a DualSense's light color for each port); it saves changes in plugins.ini as the numbered keys. Logs to `E:\Cerbios\usbpad.log` (devices found; with `USBPAD_LOG = True` also what the title did and each report every ~10 s). Shuts the real controller down on reboot. The chipset's second controller, USB1 (`0xFED08000`), has the fifth port (docs/usb-port-5.md): `host.c` runs it too, as root port 4 ("front port 5"), with an HCCA, a control and a bulk list of its own, for drives and hubs only. The board ties its over-current pins to ground, so the check is turned off (0x1200 in HcRhDescriptorA). It is reset at every title start, and given up if the title starts it itself (`fifth_watch`). Its drive is offered to usbdrive before the front ports'. Adds a thread and buffers: on a 64 MB console it counts toward the plugin limit (README). |
| `usbdrive` | USB mass storage as a hard disk partition (in testing). The kernel's `\Device\Harddisk0\PartitionN` is a table of device pointers (`disk_partitions`); usbdrive puts a device of its own in the free places from 6 (F:), or from `USBDRIVE_LETTER`'s, one for each partition of the stick (GPT; MBR with logical ones; the whole stick if it has no table), and takes them out when it is pulled. EFI, recovery and swap partitions are left out. The devices themselves stay for as long as the title runs, so an old link to one is harmless. It is a class driver on usbpad (API version 6: `bulk` transfers and devices that are no pads): `scsi.c` does bulk-only transport and SCSI, 64 KB at most a command, in the plugin's own thread. The status is fetched on its own after the data. Until usbpad has looked at the bus, all free places are taken and requests wait: the first one makes it start the bus (`usb_start`) instead of waiting for the title to do it, so a title can be loaded from the stick. FATX is mounted by the kernel, anything else by `fsd`. A pulled stick answers "no media". All devices have the driver object of `\Device\UsbDrive`, by which the overlay knows them. |
| `fsd` | Other file systems for every disk the kernel mounts (in testing). It takes the place of `FatxMountVolume` in `IopMountVolume` (`mount_call`): FATX is tried first, then the file system plugins. Those offer a table of functions (`fsd/api.h`) as `\Device\FileSystem0` and up, which fsd looks for at every mount, so the order plugins are loaded in does not matter. A volume gets a device of its own as the disk's `MountedOrSelfDevice`, and its driver answers the file requests (`files.c`). All file systems run in one worker thread, so a title the overlay has paused never holds one. `disk.c` finds the partition (MBR, GPT or none) and has a cache of 16 blocks of 4 KB; small writes wait there and go out in their order before the request is answered (`disk_finish`), so that a sector a file system changes five times for one file is written once. A read with a completion routine is waited for before the call returns: Cerbios' vdisk keeps its context on a stack that is gone by then (docs/cerbios-vdisk.md; its last read gets a copy and is not waited for), and its CCI reader wakes its thread without a priority boost, which cost up to 20 ms a read. |
| `fatfsd` | FAT12, FAT16, FAT32 and exFAT for fsd (in testing): FatFs (`fatfs.lib`, the submodule, with `config/ffconf.h`) behind fsd's table. `disk.c` joins neighbouring clusters into one transfer. |
| `ntfsd` | NTFS for fsd, reading and writing (in testing): libntfs-3g (`ntfs.lib`, the submodule, unchanged) behind fsd's table. Its `config/` stands in for what its configure script makes, `runtime.c` for the C library, and `without.c` for the parts left out (permissions, reparse points, extended attributes, messages): new files get one constant descriptor that allows everybody everything. **It has to be built for MinGW's target** (`--target=i386-w64-mingw32`, in `ntfs.lib` and `cflags`): for the usual one clang gives every enum 4 bytes, packed ones too, and the library's structures of what is on the disk are then wrong; `library.h` checks their sizes at compile time. A volume Windows has not closed (hibernated, Fast Startup, or a journal with something in it) is mounted for reading only; the library cannot replay the journal. Two things differ from the library's own driver because of faults in the library: a compressed file cannot be changed in place (emptying it first, as every replacing copy does, makes it a plain file), and a folder is listed by looking up the name after the last one, 4 KB of entries at a time, because `ntfs_readdir`'s positions are wrong once files are deleted during a listing. Free space is counted when it is first asked for, which takes a while on a big drive. Before every change `runtime.c` puts memory aside (`reserve_memory`), which `malloc` only takes from while a change is at work: a library that runs out of memory in the middle leaves the volume damaged. A write that ends inside a cluster goes to the library in two parts, because it copies all of such a one into new memory. |
| `ext4d` | ext4, ext3 and ext2 for fsd, reading and writing (in testing): lwext4 (`ext4.lib`, the submodule, unchanged) behind fsd's table, built for MinGW's target like ntfsd and with its `runtime.c`. A change goes to the drive's journal first and to its place later: at the latest with 128 blocks in the journal, or when fsd says `rest()`, 2 seconds after the last write, which leaves the drive as if unmounted. That needs writes to reach the disk in the order they are made (`FSD_DISK.in_order`: fsd's cache holds none back). A file's changes of size and blocks stay in one open transaction while it is made and written, and are committed when it is closed. The journal is only carried out, and the free space only counted again, when the drive was not unmounted; before the first write nothing on the drive changes otherwise. `config/` has the library's settings and three wrappers that include a source file of it and replace a function each, because of faults that showed in random tests: the journal's start stayed behind and was written over after one round, a block changed and freed in one go could come back when the journal was carried out (`ext4_journal.c`); the search for free blocks began at the front of the drive for every file, and far into a hole ended in an error (`ext4_balloc.c`); a transaction taken back left the superblock's counts changed, cutting a file with an empty index block lost blocks, attributes shared by several files were freed with the first, and names of 255 bytes were refused (`ext4.c`). ext4d reads by itself, a run of blocks at a time, because the caller's buffer may be a read-only page. |
| `padmacro` | Autofire and macros for usbpad's pads (in testing). usbpad's one add-on (API version 5, `addon()`): usbpad's 1 ms timer DPC gives it each pad's report before the title sees it (`filter.c`, no console code in it, so it builds on a PC), usbpad's thread calls it every 50 ms for file work, and its rows come last in the CONTROLLERS tab; it has no thread of its own. The changed report has its own serial, so the title is sent it even when the pad reports nothing new. While the overlay is open the add-on gets no report, and buttons held before that count for nothing. The modifier (Back by default) is kept from the title until it is clear what it is: with one button more, that button's macro starts when it is released, or its autofire switches if it has none (one rumble pulse on, two off: `pulse()`, over the title's rumble, which comes back after); let go alone, the title gets a 60 ms tap; held 250 ms alone, the title sees it; with anything else, all of it goes to the title at once (IGR, Back + White). Analog buttons count as pressed above 48 and released at 24. Settings are profiles A to D for each title id in `E:\Cerbios\padmacro\<TITLEID>\`: `ports.txt` (`PORT1 = A`, the front ports; `Off` is the default) and `A.txt` to `D.txt` (`MODIFIER`, `AUTOFIRE_SPEED`, and `MACRO_A` to `MACRO_RIGHT`, parsed by `macro.c` into events of a control, a value and the wait before it; also re-read when the tab picks the profile; `record.c` records them from the pad's reports, at most 2048 events, sticks in steps of 8 percent, and `macro_text` writes them the same way), written by the tab with `ini_save_file` (`ini.h`), which keeps other lines. Logs to `E:\Cerbios\padmacro.log`. |
| `perf` | Performance figures for the overlay's PERF tab and on-screen box (`perf/api.h`, `\Device\Perf`, version 2: `window(ms)`, `frames(ms)`). A 1 ms periodic timer DPC samples NV_PGRAPH_STATUS (`0xFD400700`: bit 0 the whole GPU, 3 the front end, 27 the combiner) and counts frames as steps of NV_PGRAPH_SURFACE's WRITE_3D field (`0xFD400710`, bits 20-22), or of PCRTC_START once that has not moved for 1 s. Every 1000 ms of KeQueryInterruptTime (not the PRCB's InterruptCount: every interrupt adds to that, so network load shortened the window) it closes a window: CPU % from the idle thread's KernelTime (KTHREAD +0x18; PRCB at `fs:[0x20]`, DpcTime +0x14, InterruptTime +0x18), as xbdm's counters do; GPU %; FPS; average and worst frame time; network bytes/s each way, all of it and the title's own part, from netcore's counters (none without `netcore.dll` or with the NIC down; with the box on, perf calls netcore's `init` at load, but only if `PhyGetLinkState` already shows a link, as `init` without one takes 3 s or more, part of it inside the kernel's PhyInitialize); RAM is read when asked. The tab shows the window from before the menu paused the game (overlay API v4 `paused_ms`). The box (`perf/osd.c`, with the overlay's font code built in through `perf/overlay.lib`) sits flush in a corner of the frame; a thread draws it with the CPU twice a second into one of two small write-combined pictures (allocated only once it is drawn: 720p Halo 2 leaves ~1.1 MB free on 128 MB); at each present, Cerbios' frame counter (kernel `0x80016828`, patched to jump to perf first) puts 36 words into D3D's push buffer (CDevice's `m_pPut`, at `[[0x8004313C]]`): subchannel 3 (0x62) format, pitches and offsets, subchannel 2 (0x5F) two copies, the picture blended (BLEND_AND, 56 %) and its text solid on top (SRCCOPY_AND, the background as colour key), with D3D's own beta and colour key objects, found by class in RAMHT (one solid copy without them), then D3D's default state again (the first XDKs' D3D, Halo's, has its frame buffers inside CDevice, uses subchannels 4 and 3 for this, and makes none of those objects: perf adds them), onto `m_pFrameBuffer[0]`, found by its neighbours in CDevice. Cerbios installs that hook only with `ENABLESCREENSHOTS` or `INAPPLCDENABLE`. A title that later writes its own `push handler; ret` over the function Cerbios patched (Halo 2's 720p XBE does, on D3D's Swap) is chained: perf points it at a trampoline that calls the frame counter and then the title's handler. `PERF_OSD = True` turns the box on at start and `PERF_CORNER` (`TopLeft`, `TopRight`, `BottomLeft`, the default, `BottomRight`) places it, `PERF_OVERSCAN` (0 to 10, percent of the picture) keeping it off the edges; the tab saves all three with `ini_save` (`ini.h`), when the menu closes or a second after the last change. Logs to `E:\Cerbios\perf.log`. |
| `voicepad` | Voice through usbpad's pads (in testing; `VOICEPAD = True` to turn it on). usbpad's API (version 2; 3 adds the pad's sample rate to `pad_mic` and `pad_speaker`) gains `voice()`, `communicator()` and `mute_light()`, and `USBPAD_PAD.audio` (PADAUDIO_*). vohci then shows a Communicator (045e:0283) on the Duke hub's port 2 (the top slot): its vendor request sets the rate (8000-24000 Hz, 16000 by default), and its isochronous endpoints (OUT 0x04, IN 0x85, 48 bytes) are run from the title's iso TDs, 1 ms of sound a frame, so vohci runs its frames by the kernel clock (`vohci_run`: the 1 ms timer fires only 500-700 times a second, and one frame per call left gaps in the sound) (iso EDs end the periodic list; a TD whose frames have passed retires with DataOverrun). USB DualSense: `host.c` opens its UAC1 streaming interfaces (48 kHz 16-bit) with iso TDs of its own, 4 frames each, and sets the jack routing and mute LED with output report 2. USB Xbox One / Series pad (a Series pad works on hardware): the headset is a second GIP device behind the pad (its number in the packets' flags); `pads.c` agrees on the formats (24 kHz mono in and 48 kHz stereo out are asked for, the pad may answer with others), and `host.c` runs interface 1's isochronous endpoints with a GIP packet a frame. Wired 360 pad (untested): its headset interface (protocol 03) carries G.726, 4 bits a sample, 16 kHz in and 8 kHz out, in 32-byte interrupt packets (`g726.c`, from Sun's G.721 code); status packet 08 says whether a headset is in. Bluetooth DualSense: Modxo moves its Opus frames through the mailbox's AUDIO ports (modxo/btpad_mailbox.h): microphone frames come in 0x31 reports (71 bytes, CELT 48 kHz, 10 ms), output goes out in 0x36 reports (200 bytes, CELT stereo CBR). voicepad codes them in a thread of its own (priority 15, 64 KB stack) with libopus's CELT in fixed point (the `opus` submodule, built from `voicepad/celt.lib`), and resamples between 48/45 kHz and the title's rate. The Communicator shows while a headset is in the jack (or always with `VOICEPAD_PADMIC = True`); the mute button toggles mute and its LED. `VOICEPAD_TEST = tone` gives every pad a Communicator whose microphone is a 440 Hz tone; `echo` plays each pad's microphone back to it. Logs to `E:\Cerbios\voicepad.log` (counts every 10 s with `VOICEPAD_LOG = True`). |
| `xdi` | Streams the title's picture and sound to `apps/xdi` over UDP (in testing: run in xemu only, see below). Needs `netcore.dll` with version 4 of its table (`listen(port, UDP_HEARD)`, `udp_send_from(port, ...)`: one listener besides the UDP port netiso claims), and Cerbios' frame hook (`ENABLESCREENSHOTS` or `INAPPLCDENABLE`). "xdi stream" below. |

### xdi stream

Nothing below runs, and no picture memory is held, until a viewer says hello.
`plugins/xdi/protocol.h` is the protocol (UDP port 28843), `apps/xdi/src/protocol.rs`
its other end.

- **Capture** (`capture.c`): chained at Cerbios' frame counter (`0x80016828`, after
  perf's box), it adds words to D3D's push buffer at the present. The GPU copies the
  back buffer, scaled down (class 0x89, an object made in free instance memory), into
  cached memory, then a 2x1 copy of a number: when the CPU sees the number, the
  picture is done. If the scaled copy does nothing (xemu), the frame is copied whole
  (class 0x5F) and the CPU shrinks it. The scaled object goes on **subchannel 4**:
  on 5 it broke the progress marker of newer D3Ds (method 0x310 there), and the
  title waited for the GPU forever.
- **Picture** (`encode.c`, MMX): 4x4 blocks, DXT1 from R5G6B5. Only changed blocks
  are sent, one-colour blocks in 2 bytes; every packet can be used alone, and all
  blocks are sent again within 2 s, which repairs lost ones. A whole 320x240 game
  frame is about 30 KB.
- **Sound** (`sound.c`): the samples are read from the AC'97 output ring, after the
  APU, and sent as they are (48 kHz 16-bit stereo).
- At most 8 of its packets wait in the NIC's ring of 32, so netiso keeps its room.
- The NIC is not brought up from the plugin's thread without a link; the stream then
  starts with the next title.

Checked in xemu (dashboard, a race in NFSU2 in 720p). Not proven: the GPU's scaled copy and the
sound (xemu has neither), and the CPU time on a real console.

### crashlog frame

Sent twice over. Live: the handler, once the record is saved, sends it through
netcore (polled, interrupts off, as the virtual NIC sends) and waits up to
20 ms for the NIC to take it, then reboots. If the crash was in netcore or the
NIC and this send bugchecks again, the second bugcheck finds the record saved
and goes straight to the reboot. Then from the boot after, which writes
`crash.log`: a thread waits for netcore (crashlog loads first) and for a
client to bring the NIC up, and sends it 5 times, 1 s apart, in case the live
frame was lost. The text is the same every time. Destination
`ff:ff:ff:ff:ff:ff`, EtherType `0x88B5` (shared with netstats, told apart by
the magic), then (little-endian, packed):

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `CRLG` |
| 4 | 1 | version (1) |
| 5 | 1 | reserved |
| 6 | 2 | text length (at most 1024) |
| 8 | 4 | sequence: 0 live from the crash, 1..5 from the next boot |
| 12 | 4 | the crashed title's id |
| 16 | n | the text of `crash.log` |

### netstats frame

`netstats` (needs `netcore`) brings the NIC up when it loads (before the
title's code, so every title's own networking then runs on the virtual NIC)
and broadcasts one frame a second: destination `ff:ff:ff:ff:ff:ff`,
EtherType `0x88B5`, then this payload (little-endian, packed, 68 bytes;
later versions only append; unknown fields are 0):

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `CRBS` |
| 4 | 1 | version (1) |
| 5 | 1 | payload size |
| 6 | 2 | interval, ms |
| 8 | 4 | sequence (since the title started) |
| 12 | 4 | title id (Cerbios' record) |
| 16 | 4 | uptime, ms (KeTickCount: since this title's kernel start) |
| 20 | 1 | CPU temperature, °C (SMC 0x09) |
| 21 | 1 | board temperature, °C (SMC 0x0A) |
| 22 | 1 | fan, % (SMC 0x10 × 2) |
| 23 | 1 | reserved |
| 24 | 2 | FPS × 10 (whole frames; 0: unknown, see below) |
| 26 | 2 | CPU MHz (Cerbios' measurement) |
| 28 | 4 | memory total, KB |
| 32 | 4 | memory free, KB |
| 36 | 4 | sent, bytes/s (whole NIC: netiso, title, stats) |
| 40 | 4 | received, bytes/s (frames taken off the ring) |
| 44 | 4 | the title's own sent, bytes/s |
| 48 | 4 | the title's own received, bytes/s |
| 52 | 8 | sent bytes, total |
| 60 | 8 | received bytes, total |

FPS is Cerbios' own count (`CerbiosFps`, kernel `0x8004316C` on 3.1.0): its
D3D hook counts presented frames and publishes the count once a second. The
hook is installed only with `INAPPLCDENABLE` or `ENABLESCREENSHOTS` on, so with
neither FPS stays 0. The in-app LCD reads and clears the count; with it on,
netstats only looks (every 100 ms, holding a count for 2 s), otherwise it
takes the count itself.

Received bytes count frames netcore takes off the ring: while neither netiso
reads nor the title has its receiver on, nothing is taken and nothing counted.
Without a link at load the plugin does not retry (bringing the NIC up from its
thread could race netiso's reader); frames start once netiso brings it up.
`apps/netstats/listen.py` (root) prints them.
