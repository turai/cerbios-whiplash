# cerbios-whiplash

A plugin loader and plugins for the Cerbios BIOS on the original Xbox.

> **Work in progress.** Things here are still being tested, features may be
> missing or broken, and this README is a work in progress too (expect a few
> weird sentences).

- **Want to use it?** [docs/install.md](docs/install.md) shows how to patch
  your own Cerbios with the prebuilt files.
- **Want to know what it does?** See the [plugins](#plugins).
- **Want to work on it?** See [Building](#building) and
  [Contributing](#contributing).
- **Have an idea?** New plugins and improvements to the existing ones are
  welcome: [open an issue](https://github.com/turai/cerbios-whiplash/issues/new/choose).
- **A game doesn't work as it should?** See
  [Reporting a broken game](#reporting-a-broken-game).

**Supported Cerbios: 3.1.0 Beta** (built from the Hybrid image).

- Only the latest Cerbios release is supported. When a new one comes out, the
  project moves to it, and the old one is dropped once that works on hardware.
- Plugins and the loader detect the build at boot and stay out of the way on
  an unknown one.

## What's inside

- **ROM loader** (`module/`): a small module packed into the Cerbios image. It
  loads `E:\Cerbios\Plugins\*.dll` on every title start, dashlaunch-style.
  Changing a plugin means copying a file, not reflashing.
- **Plugins** (`plugins/`): see [below](#plugins).
- **Apps** (`apps/`): netiso's companions (xvblade, netbrowse, the UIX Lite
  Launcher patch), netstats' listener, XDI's viewer, and
  [dualpart](apps/dualpart), which makes the Xbox disk's F: and G: visible to a PC.
- **Packer** (`packer/`): unpacks and repacks retail and Cerbios BIOS images,
  with its own LZX encoder. `cerbios-pack` adds the loader.

## Plugins

| Plugin | What it does |
|---|---|
| [`netiso`](#netiso) | Mounts disc images over the network |
| [`usbdrive`](#usbdrive) | USB sticks as more drives: games, homebrew, copying files (in testing) |
| [`fsd`](#other-file-systems) | Other file systems than FATX, on USB sticks and on the internal disk (in testing). Needs one or more of the following |
| [`fatfsd`](#other-file-systems) | FAT32 and exFAT for `fsd` (in testing) |
| [`ntfsd`](#other-file-systems) | NTFS for `fsd` (in testing) |
| [`ext4d`](#other-file-systems) | ext4, ext3 and ext2 (Linux) for `fsd` (in testing) |
| [`overlay`](#overlay) | A menu in the dashboard's look, over any game |
| [`usbpad`](#usbpad) | Xbox 360, Xbox One / Series and PlayStation controllers |
| [`voicepad`](#voicepad) | Voice chat through those controllers (in testing) |
| [`padmacro`](#padmacro) | Autofire and button macros on any controller (in testing) |
| [`perf`](#perf) | CPU, GPU, FPS and network speed on screen |
| [`titleoverlay`](#titleoverlay) | Replaces a game's files without touching the image |
| [`titlepatch`](#titlepatch) | Byte patches per game |
| [`needforenhance2`](#needforenhance2) | Need for Speed Underground 2 in 720p (128 MB, best overclocked) |
| [`fanquiet`](#fanquiet) | Stops the fan boost when overclocked |
| [`crashlog`](#crashlog) | Saves a log when the console crashes |
| [`netstats`](#netstats) | Sends temperatures and other figures to a PC |
| [`xdi`](#xdi) | Shows the console's picture on a PC, for testing without a display (in testing) |
| [`netcore`](#netcore) | The network layer the network plugins need |
| [`ledtest`](plugins/ledtest) | Minimal sample plugin |

- **Settings** go in `E:\Cerbios\Plugins\plugins.ini`.
- **Logs** go to `E:\Cerbios\`. Logging is always on while the plugins are
  being tested: the loader and most plugins write one on every boot. A log
  longer than 64 KB becomes `<name>-old.log` at the next start.
- **Update the BIOS along with the plugins:** the code that writes the logs is
  in the loader. With an older BIOS the plugins work, but most write no log.
- **More details**, such as the plugin ABI and recovery, are in
  [docs/plugins.md](docs/plugins.md).

> **Too many plugins at once can break games on a stock 64 MB console.** Load
> only the plugins you use.

<details>
<summary>Why, and an example</summary>

- Every plugin takes some memory: its image, buffers, and for most a thread.
  Memory-tight games fail to start when too much is gone.
- Halo 2 crash-loops at boot on 64 MB with crashlog, netcore, netiso,
  titlepatch and netstats all loaded (its intro video player gets nothing,
  bugcheck 0x1E). It runs once netstats is removed.
- A 128 MB upgrade gives them room.

</details>

### netiso

[`netiso`](plugins/netiso) mounts disc images over the network, the same way
Cerbios' virtual disc mounts them from the hard drive. Needs `netcore`.

It finds the server by itself on the same network. If it can't, name one with
`NETISO_SERVER = a.b.c.d`.

**The server:** [`xvblade`](apps/xvblade) (Rust), on a NAS or another always-on
box on the same network as the Xbox.

- Start it with `xvblade -d <ISO folder>`. It needs no root.
- Let UDP port 28842 in through the firewall.
- Packaged for Debian, Arch and NixOS.
- It comes with `xvbx`, a **FAST** XISO/CCI packer: it turns a Redump image into a
  much smaller XISO or CCI, splits it for the Xbox's own disk with a
  `default.xbe` that starts it, and extracts and builds images. Need for Speed
  Underground 2 (7.8 GB) becomes a CCI in 1 second on a fast PC (24 threads,
  files in memory), about 30 times faster than with Repackinator
  ([details](apps/xvblade/README.md#making-extracting-and-rebuilding-images)).
- **TODO:** Windows and macOS. They build, but are not tested with a console
  yet.

**Picking a game on the Xbox:**

- [`netbrowse`](apps/netbrowse): an XBE that lists the server's images and
  mounts one.
- [`uixlite`](apps/uixlite): a "Network" category in UIX Lite 0.6's Launcher
  that lists the images and boots one, so no separate XBE is needed.
- The overlay's NETWORK tab (with the overlay plugin): the same list over the
  dashboard or a running game. X pins a game to the top, the last three started
  come next, left/right jump by first letter.

### usbdrive

[`usbdrive`](plugins/usbdrive) shows the partitions of a USB stick as more
partitions of the hard disk, so programs use them like any other drive. XBEs and
disc images start from them. Needs `usbpad`, and for sticks formatted on a PC `fsd`
with `fatfsd`, `ntfsd` or `ext4d` ([other file systems](#other-file-systems)).

- **To use it,** plug the stick in with a USB-to-Xbox port adapter. Each partition
  (GPT or MBR) gets a letter, the free ones from F: to N:, for as long as the stick
  is in. `USBDRIVE_LETTER = H` starts at H:. One stick at a time.
- **The [overlay](#overlay)** lists them in its FILES tab, with a USB symbol, as soon
  as the stick is in.
- **Dashboards** do not know drives that come and go, so have the stick in when they
  start. UIX Lite also needs General Settings > **Rescan Partitions** in its
  configuration, once. It knows F: and G: only.
- **It is slow:** about 1 MB/s, all that the Xbox's USB 1.1 can do. Games load
  much longer than from the hard disk.
- **Copying in UIX looks like a freeze.** There is no progress bar and the menu
  stands still until the copy is done: about 3 minutes for 133 MB.
- **USB hard disks** need their own power supply in a controller port, which is not
  made for what they draw. One has been tried so far, a 2.5" HGST Touro Mobile on the
  [fifth port](docs/usb-port-5.md) of a 1.6: Halo 2 ran from it.
- **A fifth USB port** is on every console's chipset, without a socket. If you solder
  one on, a USB drive can stay inside: [how to](docs/usb-port-5.md).

> **Warning: do not use a dashboard's Format while a stick is plugged in.** What it
> does to the stick is untested.

<details>
<summary>What was tested</summary>

- On hardware (128 MB, UIX Lite 0.6, exFAT sticks of 8 and 64 GB): netbrowse,
  GTA San Andreas as extracted files, Batman Begins as a CCI, and copying files
  to the stick, read back the same.
- In xemu: FATX, FAT32, exFAT, NTFS and ext4 sticks, sticks with four and five
  partitions, changing sticks, and pulling the stick out while it is read or written.
- The fifth port on hardware, on a 1.0 and a 1.6: an exFAT stick was found on both.
  On the 1.6, Batman Begins ran from it as a CCI, and a file copied to it read back the same.
- `E:\Cerbios\usbdrive.log` has the stick's name and its partitions;
  `USBDRIVE_LOG = True` adds its speed.

</details>

### Other file systems

The Xbox knows only its own file system, FATX. [`fsd`](plugins/fsd) lets it use
others, for reading and writing, so a stick formatted on a PC works in the Xbox.
Each file system is a plugin of its own beside `fsd`: leave out the ones you do not
need, and they take no memory.

| Plugin | File systems | Memory for its code | At most while it runs |
|---|---|---|---|
| `fsd.dll` (always needed) | none | 14 KB | 68 KB, once there is a drive that needs it |
| [`fatfsd.dll`](plugins/fatfsd) | FAT32, exFAT | 27 KB | 1 KB for each open file, up to 17 KB for a large one in many pieces |
| [`ntfsd.dll`](plugins/ntfsd) | NTFS | 105 KB | about 310 KB for each NTFS drive |
| [`ext4d.dll`](plugins/ext4d) | ext4, ext3, ext2 | 83 KB | about 170 KB for each such drive |

> **64 MB consoles are not officially supported.** It may work there: use as few
> plugins as possible, and exFAT if you can choose.

- **Use exFAT if you can choose:** it needs the least memory, and every PC knows it.
  FAT32 works too, but holds no file over 4 GB. NTFS and ext4 are for drives that
  already have them. ext4 is about as fast as exFAT; many small files take about
  twice as long to copy to NTFS.
- It works for the hard disk's F: and G: too, if they are formatted that way
  (exFAT on F: works on a 1.4; NTFS and G: were tested in xemu only).
  [`dualpart`](apps/dualpart) makes them visible to a PC, which
  can then format them and copy games onto them.
- Names may be longer than FATX's 42 characters.
- FATX drives stay with Cerbios' own code.
- `FATFSD_FAT = False` and `FATFSD_EXFAT = False` in `plugins.ini` turn off one of
  the two. That saves no memory.
- When there is too little memory left, a change is refused before it begins, so
  that nothing on the drive is left half done.

**On NTFS drives:**

- A drive that Windows did not shut down properly can only be read, and so can one
  from a PC with Fast Startup on. Use "Safely remove" in Windows.
- Files that Windows compressed can be read, replaced and deleted, but not changed.
  Encrypted ones cannot be opened.
- The first look at the free space of a big drive takes a while: about 15 seconds
  for 500 GB over USB (calculated, not measured).
- Switching the Xbox off or pulling the stick while it writes loses the file that
  was being written. Run `chkdsk X: /f` in Windows afterwards: the drive needs a
  repair, and Windows does not notice that by itself.

**On ext4 drives:**

- Switching the Xbox off or pulling the stick while it writes does not damage the
  drive: changes go through its journal, as in Linux. Only what was written in the
  last moments is lost. ext3 works the same way.
- ext2 has no journal. After such a moment the Xbox only reads it until you run
  `e2fsck` on a PC.
- A drive that Linux did not unmount can often only be read. Mount and unmount it in
  Linux once.
- Linux can have `Readme` and `README` in one folder. The Xbox opens the one that is
  spelled as the program asks, else the first that fits.
- Of the attributes only "read-only" is kept, not "hidden" or "system". New files
  belong to root, and everybody may read and change them.
- Links are listed, but cannot be opened. Encrypted files cannot be read.
- What `mkfs.ext4` makes without options works. A few features you have to ask it for
  do not: `fsd.log` or `ext4d.log` says so.

<details>
<summary>What was tested, and credits</summary>

- exFAT on hardware, as described under [usbdrive](#usbdrive). FAT32, NTFS and ext4
  in xemu only: about 1200 file checks each, then a check of the drive on a PC (NTFS
  with Windows' `chkdsk`, ext4 with `e2fsck`).
- ext4 on a PC as well: about 7000 simulated power cuts, after which the drive and
  every file closed before were right, and drives exchanged with Linux in both
  directions.
- The memory figures for NTFS and ext4 are from the checks in xemu, while writing;
  reading takes less. A large file in very many pieces takes more.
- Logs in `E:\Cerbios\`: `fsd.log` lists the drives it found; `ntfsd.log` and
  `ext4d.log` are only there after a problem.
- The FAT code is [FatFs](http://elm-chan.org/fsw/ff/) by ChaN, the NTFS code is
  [NTFS-3G](https://github.com/tuxera/ntfs-3g) by Tuxera and others, and the ext4 code
  is [lwext4](https://github.com/gkostka/lwext4) by Grzegorz Kostka and others in the
  version kept up by
  [antimatter-studios](https://github.com/antimatter-studios/lwext4). NTFS-3G and one
  file of lwext4 are under the GPL, version 2 or later; the EXCEPTION for the Cerbios
  authors does not cover them. All three are git submodules: run
  `git submodule update --init` once before building.

</details>

### overlay

[`overlay`](plugins/overlay) is a menu in the stock dashboard's look that opens
over a running game. Needs `usbpad`, and the stock 5960 dashboard's files on C:.

- **To open it,** press Guide, or hold Back + White for a second. B closes it.
- For the 3D menu, add `gpu.dll` and set `OVERLAY_GPU = True`.

> **How the menu looks depends on how much memory the game leaves free.** The
> less there is, the less the menu uses: it has fewer animations and looks worse.
> **This is intentional,** so that it still opens in games that use nearly
> everything.

It chooses each time it opens, so the same game can show different versions, for
example one in its intro and another while you play.

| Free memory | The menu |
|---|---|
| Plenty (128 MB consoles) | 3D and animated, with the smoothest edges |
| About 4 MB or more (9 MB in 720p) | 3D and animated, with rougher edges |
| Less | Still pictures of the 3D menu. You can see it being painted |
| Almost none | "Not enough memory". B goes back to the game |

On a 128 MB console the menu can use the upper 64 MB, so it is 3D even in games
that fill the lower half, such as Halo in 720p. This needs the current BIOS image
as well as the current `gpu.dll` and `overlay.dll`.

The still pictures are made on the dashboard the first time, in about a minute.
Until then the menu is plainer when memory is short.

### usbpad

[`usbpad`](plugins/usbpad) makes modern USB controllers work on the original
Xbox, through a USB-to-Xbox port adapter.

**Supported controllers:**

- wired Xbox 360 controllers
- Xbox One and Series controllers
- DualSense and DualShock 4
- controllers that pose as one of these: the Retro Fighters Hunter 360's
  ShanWan dongle comes up as a DualShock 4

**Good to know:**

- Games see an original Xbox controller. LB/L1 is White and RB/R1 is Black.
- Original controllers keep working.
- PrometheOS does not use these controllers: usbpad only runs under Cerbios.
- **Known bug:** once, with the wired 360 controller, the fan stopped at boot
  (the SMC reported 0%). The cause is unknown. It has not been seen since.

<details>
<summary>What was tested</summary>

- Tested on hardware in UIX and Halo 2, with rumble: Duke, S, the OG Hunter, a
  wired 360 controller, the Hunter 360 dongle, a DualSense and an Xbox Series
  controller.
- 21 games were played on a 64 MB console with a DualSense over Bluetooth.
- The Series controller turns itself off when USB goes quiet. usbpad keeps the
  bus running over a title switch, and at a cold boot wakes the controller with
  a USB suspend and resume.

</details>

**Bluetooth controllers (testing, not yet stable)** need a Pico W Modxo built from
[`modxo/`](modxo). They come in as players too.

| Controller | Works on hardware | A report about every |
|---|---|---|
| DualSense | pairing, reconnect, rumble, turning it off, IGR | 1.3 ms, also while a game streams over Wi-Fi |
| Xbox Series (Bluetooth LE) | pairing, reconnect, rumble, IGR | 15 ms |

**Settings for every controller:**

- `USBPAD_POLL1MS = True`: games read the controllers every 1 ms instead of 4.
- `USBPAD_LOG = True`: a status line every 10 s in `usbpad.log`.
- `USBPAD_DEADZONE` (percent): the stick dead zone.
- `USBPAD_ANTIDEADZONE` (percent): skips the game's own dead zone, so the
  smallest move already counts. Details in [docs/plugins.md](docs/plugins.md).

**The overlay's CONTROLLERS tab** (with the overlay plugin), while a game runs:

- shows each port's controller, with the battery of a DualSense or Series
  controller over Bluetooth
- opens Bluetooth pairing; hold Black for 2 seconds on that row to forget every
  paired controller and pair again, or on the Port row to forget only that one
  (needs the Pico W's Modxo updated too)
- changes each port's dead zones and `voicepad` volumes
- sets a DualSense's light bar color: 16 steps around the rainbow, or the
  player's own (`USBPAD_LIGHT`, 1 to 16 or 0). Over Bluetooth this needs the
  Pico W's Modxo updated too.

The tab saves its settings per port in `plugins.ini`, as `USBPAD_DEADZONE1` to
`4` and so on. Keys without a number set every port that has none of its own.

> **These settings belong to the port, not to the controller.** If players have
> their own settings, connect the Bluetooth controllers in the same order every
> time.

<details>
<summary>How controllers get their ports</summary>

- Wired controllers always have the port they are plugged into.
- Bluetooth controllers get ports in the order they connect: the first is port
  1, the next port 2. If something is plugged in there, it is the next free one.
- usbpad cannot tell which controller is whose.

</details>

<details>
<summary>The controller icon, and credits</summary>

- The icon needs `plugins/overlay/pad.ovi` in `E:\Cerbios\overlay\`. Without it
  the tab shows the orb.
- It is our own model. Its dimensions come from
  [Wesk's 3D scans of a Controller S](https://bitbuilt.net/forums/threads/xbox-s-oem-controller-scan.3829/),
  which we got from [Deses' GrabCAD page](https://grabcad.com/deses.12-1/models).
  Thank you!

</details>

### padmacro

[`padmacro`](plugins/padmacro) (**in testing**; autofire works in Halo 2) adds
autofire and macros to any controller. Needs `usbpad`, and the overlay to turn it
on.

1. In the game, open the overlay's CONTROLLERS tab and pick a **Macro
   profile**, A to D, for your port. It is Off by default.
2. Close the menu. Hold **Back** and press a button: the controller shakes
   once and that button now has autofire. Do it again to turn it off (two shakes).

- A, B, X, Y, Black, White and the triggers can have autofire. White cannot
  while the modifier is Back: Back + White opens the overlay.
- Autofire is always off when a game starts.
- The game still gets Back: a tap when you let go of it, a hold after a quarter
  of a second. IGR combinations go through.
- The tab also changes the modifier (Back, White, Black, L3, R3) and the speed
  (5 to 30 presses a second). A game at 30 fps sees 15 at most.
- Every game has its own profiles, and ports can share one: a change to it is
  for all of them. They are text files in `E:\Cerbios\padmacro\<TITLEID>\`.
- The log is `E:\Cerbios\padmacro.log`.

**To record a macro**, in the CONTROLLERS tab:

1. On **Record macro**, choose its button with left / right and press A. The menu
   closes and the controller shakes once.
2. Play it. Recording starts at your first press.
3. Press the modifier to stop. Two shakes: saved. Three: nothing was saved.

Hold Black for 2 seconds on that row to delete the button's macro. Opening the
menu while recording gives the recording up.

**Macros** are lines in a profile's file (`A.txt` to `D.txt`), recorded or
written by hand. `MACRO_B` plays when you hold the modifier, press B and let go
of it; pressing the modifier again stops it. A button with a macro has no
autofire.

```
MACRO_B  = Black LT LT Right Right
MACRO_Y  = +A 50 -A 30 +X 500 -X
MACRO_UP = LX=100 +RT 1000 LX=0
```

- `A` is a tap: 50 ms down, 50 ms up. `+A` presses, `-A` releases, a number
  waits that many milliseconds.
- Buttons: `A B X Y Black White LT RT Up Down Left Right Start Back L3 R3`. All
  but the last four can have a macro.
- Sticks: `LX LY RX RY`, from -100 to 100 percent. 0 is the centre.
- A line with a mistake is left out, and the log says at which word.
- The file is read when a game starts and when you pick the profile in the tab.

### voicepad

[`voicepad`](plugins/voicepad) (**in testing**, off by default) gives voice chat
through usbpad's controllers. Needs `usbpad`.

Games see an Xbox Communicator in the controller's top slot whenever a headset
is plugged into one of these:

- a DualSense, on USB or over Bluetooth (Pico W Modxo)
- a wired Xbox One / Series controller (no sound over Bluetooth)
- a wired 360 controller (**untested**; its output is 8 kHz)

The DualSense's mute button mutes it and lights its mute LED.

**Settings:**

- `VOICEPAD = True`: turns it on.
- `VOICEPAD_PADMIC = True`: uses the DualSense's own microphone and speaker
  when nothing is in the jack.
- `VOICEPAD_MICGAIN` and `VOICEPAD_VOLUME`: in percent.
- `VOICEPAD_TEST = tone`: the game hears a 440 Hz tone.
- `VOICEPAD_TEST = echo`: each controller plays its microphone back.
- `VOICEPAD_LOG = True`: sound counts every 10 s in `voicepad.log`.

**Tested** in Rainbow Six 3 with a DualSense (USB and Bluetooth) and a Series
controller (USB). A chat with another player is not tested yet.

<details>
<summary>Sound formats, building and the log</summary>

| Controller | Connection | Sound format |
|---|---|---|
| DualSense | USB | uncompressed (PCM), 48 kHz |
| DualSense | Bluetooth | Opus (CELT), 48 kHz |
| Xbox One / Series | USB | uncompressed (PCM), 24 kHz microphone, 48 kHz output |
| Xbox One / Series | Bluetooth | no sound |
| Xbox 360 | USB | G.726, 16 kHz microphone, 8 kHz output |

- The Xbox does the Opus coding itself: about 5-10% of the CPU while sound plays.
- The Opus code is libopus's CELT, a git submodule: run
  `git submodule update --init` before building.
- The log is `E:\Cerbios\voicepad.log`.

</details>

### perf

[`perf`](plugins/perf) shows CPU, GPU, FPS, frame times and (with `netcore`)
network speed each way, measured in 1 s windows. They are:

- on the overlay's PERF tab
- in a small box in a corner of the running game, MangoHud style

**Settings**, also on the PERF tab's first three rows:

- `PERF_OSD = True`: shows the box.
- `PERF_CORNER = TopLeft`, `TopRight`, `BottomLeft` or `BottomRight`.
- `PERF_OVERSCAN = 0` to `10` (percent): moves the box in from the edges, for a
  screen that cuts them off. 0 is right in the corner.

**The box needs** `EnableScreenshots` or `InAppLCDEnable` on in Cerbios (it is
drawn at Cerbios' frame hook), and the stock dashboard's font on C:. It does not
need the overlay plugin. After the overlay closes, the box comes back about a second
later, once it has measured a full second of the game itself.

**The Net line** means that `netcore` runs the network, not that there is
traffic. It can be missing while the network works, and **this is intentional**:

- It can be missing in the dashboard after a cold boot, if the link comes up
  only after the plugins load (WiFi bridges). The dashboard's own traffic, such
  as FTP, is not counted then.
- It appears once `netiso` uses the network or the next title starts.

<details>
<summary>Why the Net line works this way</summary>

- With the box on when a game starts and a network cable in, perf has `netcore`
  start the network. The speeds then show in games nothing else uses it for.
  This takes about 320 KB of memory.
- Without a link, perf leaves the network alone and does not wait: waiting would
  slow down every boot without one.
- Taking the network over later would disturb the title already using it.

</details>

<details>
<summary>What it costs, and what the figures mean</summary>

- The box costs next to nothing. It is redrawn twice a second and the GPU copies
  it onto each frame (36 words in the game's own command buffer).
- FPS counts the GPU's frames, not the hook's.
- GPU % is the time the GPU is busy, waiting on memory included.

</details>

### titleoverlay

[`titleoverlay`](plugins/titleoverlay) replaces or adds a game's disc files with
files from the HDD, without touching the image. Mods that ship as changed files
(a patched `default.xbe`, a config file, translated text) work with the plain
redump, ISO or CCI.

**To use it,** put the files in `E:\Cerbios\titleoverlay\<TITLEID>\`, in the same
folders as on the disc. `<TITLEID>` is the game's title id in hex, e.g.
`4D530064` for Halo 2.

- The game sees one merged disc: the HDD file where there is one, the disc
  everywhere else. New files and folders work too.
- It works with the DVD drive, an image on the HDD and netiso.
- **Tested on hardware:** Halo 2 HD (grimdoomer's 720p, its `default.xbe` and
  `hd_config.ini`) on the stock Halo 2 over netiso.
- **Still untested:** a real game or file browser listing an overlaid folder.

<details>
<summary>Long file names</summary>

FATX limits HDD names to 42 characters. For longer disc names, put a `names.txt`
in the title's folder, with one `disc path = HDD path` per line:

```
maps\a_very_long_map_name.map = maps\long1.map
```

</details>

<details>
<summary>What is merged, how listing was tested, and the log</summary>

- Merged: opening a file (also the kernel loading `default.xbe`), checking that
  it exists, and listing a folder.
- Folder listings and the exists check were tested only in an unconventional
  way. A temporary self-test built into the plugin listed `D:\` and an added
  folder through the hooked kernel calls while Halo 2 ran in xemu, and logged the
  result. No game or dashboard listed the merged disc.
- The game's opens are logged to `E:\Cerbios\titleoverlay.log`.

</details>

### titlepatch

[`titlepatch`](plugins/titlepatch) applies byte patches per title from
`E:\Cerbios\titlepatches.txt`, before the game's entry point. The files on disk
stay as they are.

`plugins/titlepatch/jmp2tp.py` turns a `.jmp` patch into these lines. It takes the
original bytes from the game's XBE, ISO or CCI.

The `.jmp` patches (widescreen, 720p and more) come from
[Jay's Xbox Patch Hub](https://jayxbox.com/Retail-Game-Modification/PatchHub.php).

### needforenhance2

[`needforenhance2`](plugins/needforenhance2) runs Need for Speed Underground 2
(USA) in native 1280x720, widescreen, at 30 fps.

**Needs a 128 MB console, and overclocking it is strongly recommended.** The game
is clearly smoother that way. Even overclocked it drops below 30 fps once in a while;
at stock clocks it does so far more often, mostly to 26 to 29 fps. The same console,
driving around the city and the hills:

| | Overclocked | Stock clocks |
|---|---|---|
| CPU / GPU / memory | 802 / 292 / 219 MHz | 733 / 233 / 200 MHz |
| Time at a full 30 fps | 99 % | 82 % |
| Frames that come late | 0.3 % | 3.1 % |

Cerbios sets the clocks: see "Overclocking" in `cerbios.ini`, and read the warning
there. Every console has its own limit, so go up in small steps. With a faster CPU
also set `AdvCPUSupport = True`, or the game itself runs too fast.

What the plugin does:

- draws the game at the full 1280x720 with a widescreen field of view
  (Nemesis2000's patch)
- keeps menus and HUD undistorted and moves the race HUD into the corners
- makes the game's drawing cheaper, with hardly a visible difference. Without
  that, native 720p ran at about 20 fps even overclocked
- fixes what goes wrong at 720p: a ghost image from the speed blur, raindrops that
  covered only part of the picture, and sprites the game parks off-screen

**Settings.** None are needed. The ones you may want, in `plugins.ini`:

| You want | Set | The price |
|---|---|---|
| More speed | `NFSU2_RENDERWIDTH = 1024` | a softer picture (1024x576, scaled up) |
| No blur with nitrous and at high speed | `NFSU2_SPEEDBLUR = False` | none |
| Tire smoke | `NFSU2_TIRESMOKE = True` | slower when the tires smoke, most of all in drift races |
| Up to 60 fps | `NFSU2_60FPS = True` | uneven: only easy places get there |
| The HUD further in, for a TV that crops the edges | `NFSU2_OVERSCAN = True` | none |

The overlay's MODS tab (with the overlay plugin) switches some of them while you play:
speed blur, color filter, fast pad, and tire smoke (from the next race on).

<details>
<summary>All settings</summary>

See also [docs/plugins.md](docs/plugins.md). Each line shows the default.

The picture:

- `NFSU2_RENDERWIDTH = 1280`: render width, a multiple of 64 from 640 to 1280 (the
  height is 9/16 of it). Below 1280 the picture is scaled up. That helps wherever the
  GPU is the limit. Menus and HUD look the same at every width
- `NFSU2_HEADLIGHTS = True`: the light of your car's headlights on the road
- `NFSU2_COLORFILTER = True`: the game's color filter (darker, more contrast, a tint
  that depends on the place), done by the video output instead of the GPU
- `NFSU2_SPEEDBLUR = True`: zoom blur with nitrous and at high speed
- `NFSU2_POSTFX = False`: two more full-screen effects. Nobody saw a difference in our
  tests, and they are slow
- `NFSU2_TIRESMOKE = False`: tire smoke on the road (wheelspin, skids, drifts).
  Dirt, grass and water sprays are always there
- `NFSU2_OVERSCAN = False`: pulls the race HUD further in

Speed. These are only worth changing to track down a problem
([how they work](plugins/needforenhance2/README.md)):

- `NFSU2_60FPS = False`: lets the game run faster than 30 fps where it can
- `NFSU2_THIRDBUFFER = True`: a third frame buffer, so a single slow frame does not
  show
- `NFSU2_OVERLAP = True`: CPU and GPU work at the same time
- `NFSU2_LEANPASSES = True`: leaves out drawing steps without a visible result (works
  only while `NFSU2_POSTFX` is off)
- `NFSU2_FASTLIGHTS = True`: cheaper headlights that look the same
- `NFSU2_FASTPAD = True`: controller input counts one frame earlier. This
  makes up for the frame that `NFSU2_OVERLAP` adds
- `NFSU2_MINSIZE = 30`: leaves out walls and plants that look smaller than this many
  pixels (`0`: draws them all)
- `NFSU2_FARLOD = 80`: plants that look smaller than this are drawn in their simplest
  version (`0`: never)

</details>

<details>
<summary>Performance, and the console it was measured on</summary>

- Where the game drops below 30 fps, the GPU is nearly always the limit, and the CPU
  only in a few places. So a faster GPU helps most.
- Measured on one console with a 128 MB RAM upgrade, at the highest clocks it runs
  stable with and at stock clocks, in free roam.
- A 64 MB console cannot run the plugin at all: the 720p buffers do not fit. The
  plugin also raises the kernel's limit that keeps contiguous memory below 64 MB.

</details>

### fanquiet

[`fanquiet`](plugins/fanquiet) stops the fan boost that Cerbios applies when
overclocked. Set `OCFANBOOST = false`.

> **Warning: only use this with proper cooling.** The single stock fan is not
> enough for an overclocked console without the boost.

### crashlog

[`crashlog`](plugins/crashlog) records a bugcheck: the code, parameters and
caller.

- It saves them, quick-reboots, and writes them to `E:\Cerbios\crash.log` on the
  next boot.
- With `netcore` loaded it also broadcasts the log on the LAN, at the moment of
  the crash and again after the reboot.
  [`listen.py`](apps/netstats/listen.py) prints it.

### netstats

[`netstats`](plugins/netstats) broadcasts figures once a second as a raw Ethernet
frame. Needs `netcore`.

- It sends temperatures, fan, CPU clock, free memory and the network rate (whole
  NIC and the game's own).
- [`listen.py`](apps/netstats/listen.py) prints them on a PC.

### xdi

[`xdi`](plugins/xdi) (**in testing**) streams what the console shows and plays to
a PC on the same network, without a capture card. Needs `netcore`, and
`EnableScreenshots = True` in `cerbios.ini` (Cerbios' own frame hook).

> **For testing a console without a display attached.** It is not meant for
> playing games or capturing gameplay: the picture is small, compressed and late.

**The viewer:** [`apps/xdi`](apps/xdi) (Rust; see its [README](apps/xdi/README.md)).
Start `xdi` and it finds the console. It also takes screenshots and records
videos (with ffmpeg).

- The picture is 240 lines at 30 fps by default, 0.2 to 0.8 MB/s in the tests so
  far. The sound is not compressed (0.2 MB/s).
- Nothing is captured or sent while no viewer runs. One viewer at a time.
- **Not visible:** the boot screen, crashes, the overlay menu while it pauses the
  game, and programs that do not draw through Direct3D.

Settings:

- `XDI = False`: off.
- `XDI_LINES`: height of the picture (120 to 480, default 240).
- `XDI_FPS`: frames a second at most (5 to 60, default 30).
- `XDI_GPU = False`: the CPU shrinks the picture instead of the GPU. Slower, and
  the thing to try if a game freezes while it is watched.
- The log is `E:\Cerbios\xdi.log`.

### netcore

[`netcore`](plugins/netcore) is the shared network layer. It owns the NIC and the
title's virtual NIC, and network plugins send and receive through it, so they can
share the one NIC. `netiso`, `netstats` and `xdi` need it.

- The console gets its address by DHCP, or netcore takes the one the game got.
- For a fixed address, set `NETCORE_IP`, `NETCORE_MASK` and `NETCORE_GATEWAY`.

> **Update `netcore`, `netiso`, `netstats`, `crashlog` and `usbpad` together.**
> They do not work with a netcore from before the change to UDP, nor the older
> ones with this netcore.

## Building

**Ready-made:** the [`build` action](.github/workflows/build.yml) runs on every
push to main. Its zips are on the run's page.

<details>
<summary>What the action builds</summary>

- The plugins, the loader, netbrowse and the Pico W Modxo.
- The packer, xvblade, xvbx and dualpart, for Linux and Windows (x64, arm64) and
  macOS (arm64).
- Pushing a tag `v*` makes a release of the zips.
- It takes RXDK's latest version, as upstream keeps no older ones.
  `BUILD-INFO.txt` in the zips names it.

</details>

**By hand,** you need:

- clang and make, for the packer
- the RXDK toolchain in `~/.local/share/rxdk` (or `RXDK=` / `RXDK_LLVM=`), for the
  loader and plugins

`.github/scripts/install-rxdk.sh` installs RXDK on Linux x64 (it leaves an
existing one alone). `shell.nix` provides the host part.

```
make -C packer               # packer/packer
module/build.sh              # module/build/module.sys
plugins/build.sh             # plugins/build/*.dll
packer/cross.sh out/packer   # the packer for every platform (needs zig)
modxo/build.sh               # Pico W Modxo with Bluetooth controllers (see modxo/README.md)
```

**Make a plugin-enabled BIOS** (bring your own Cerbios image; none is included):

```
packer/packer cerbios-unpack Cerbios.bin unpacked
cp module/build/module.sys unpacked/
packer/packer cerbios-pack unpacked cerbios-whiplash.bin
```

Then copy the plugins you want to `E:\Cerbios\Plugins\`.

**Recovery:** a Cerbios recovery boot (eject power-on, or PrometheOS's safe mode)
skips all plugins. See [docs/plugins.md](docs/plugins.md).

### Tests and tools

- `module/test/run.sh`: runs the loader under qemu-i386 against a fake kernel.
- `plugins/netiso/test/host.c`: netiso's client and netcore's IP code on a PC,
  against a running xvblade.
- `plugins/netcore/test/ip_test.c`: unit test of netcore's IP code.
- `plugins/xdi/test/`: `encode_test.c` (the picture's compression, with lost
  packets), `sound_test.c`, and `fake_console.c`, a console for the viewer.
- `cargo test` in `apps/xvblade` and `apps/dualpart`.
- `make -C packer test`: LZX round trip against stock kernels in `res/` (not
  included).

## Reporting a broken game

[Open an issue](https://github.com/turai/cerbios-whiplash/issues/new/choose) and
pick **Broken game**. The form asks for:

- which game it is (title and region)
- how it is broken, and how it should work
- whether it works without the plugins
- the console's memory (64 or 128 MB) and the plugins you load
- the logs from `E:\Cerbios\`, copied right after it happens
- the Redump hash of your image, if you have it (welcome, not required)

> **Only report games from a known good dump:** a Redump image, an XISO, or files
> extracted from one of those. **No reports from the "you know which" HDD ready
> archive.**

## Contributing

This project is mostly written by, and meant to be worked on with, an LLM coding
agent. A human sets the direction and tests on real consoles.

The code comments and docs are dense working notes (addresses, why each check
exists, what was tried on hardware), so an agent can pick the work up again.

**That is not a licence to vibe-code.** Every change, by an agent or a person,
starts from a plan:

- what it is for
- how it fits the existing design
- what could break (a bricked boot, a corrupted disk, another Cerbios build)
- how it will be checked

Read the code and docs it touches first, keep the change as small as the plan
needs, and verify it before calling it done. Code that nobody can explain does
not go in.

## Docs

- [docs/install.md](docs/install.md): installing the prebuilt files
- [docs/plugins.md](docs/plugins.md): the loader, the plugin ABI and recovery
- [docs/cerbios-sdk.md](docs/cerbios-sdk.md): Cerbios internals plugins use, per
  build
- [docs/cerbios-vdisk.md](docs/cerbios-vdisk.md): the virtual disc driver netiso
  hooks
- [docs/nic-trap.md](docs/nic-trap.md),
  [docs/xdk-nic-driver.md](docs/xdk-nic-driver.md): NIC notes
- [modxo/README.md](modxo/README.md): Bluetooth controllers through a Pico W Modxo
  (testing): build, flash layout, pairing, debugging
