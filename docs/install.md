# Installing cerbios-whiplash from the prebuilt files

You patch your own copy of Cerbios on a PC, flash the result, and copy the
plugins you want to the Xbox. No Cerbios image is included here.

## What you need

- **Cerbios 3.1.0 Beta, Hybrid image**, not patched by anything else. Other
  versions are not supported; the packer refuses a build it does not know.
- A way to flash a BIOS **and a way back if it does not boot**: a modchip with
  a second bank or PrometheOS, for example. Do not flash your only bank without one.
- FTP access to the Xbox, or another way to copy files to `E:`.
- Two downloads from the release (or from a run of the `build` action, where
  they are all inside one `cerbios-whiplash` zip):
  - `cerbios-whiplash-xbox.zip`: the plugins and netbrowse
  - the tools for your PC:

| PC | Zip |
|---|---|
| Windows (**TODO**: not fully tested) | `cerbios-whiplash-windows-x64.zip` |
| Windows on ARM (**TODO**: never run) | `cerbios-whiplash-windows-arm64.zip` |
| Mac with Apple silicon (**TODO**: never run) | `cerbios-whiplash-macos-arm64.zip` |
| Linux | `cerbios-whiplash-linux-x64.zip` |
| Linux on 64-bit ARM (Raspberry Pi, some NAS) | `cerbios-whiplash-linux-arm64.zip` |

## 1. Patch your Cerbios

1. Unzip the tools.
2. Put your Cerbios image in the unzipped folder, next to `packer`, and name it
   `Cerbios.bin`.
3. Open a terminal and **go into that folder with `cd`**. The commands below only
   work from there. With the zip unpacked in Downloads, for example:

   ```
   cd ~/Downloads/cerbios-whiplash-linux-x64
   ```

   Use the name of your own folder. On Windows you can also open the folder,
   right-click an empty spot and choose **Open in Terminal**.
4. **Only on a Mac:** allow the downloaded programs to run (they are not signed
   by Apple):

   ```
   xattr -d com.apple.quarantine packer xvblade xvbx dualpart
   ```

5. Run the commands for your system.

Windows (PowerShell):

```
.\packer.exe cerbios-unpack Cerbios.bin unpacked
copy module.sys unpacked\
.\packer.exe cerbios-pack unpacked cerbios-whiplash.bin
```

Linux and macOS:

```
./packer cerbios-unpack Cerbios.bin unpacked
cp module.sys unpacked/
./packer cerbios-pack unpacked cerbios-whiplash.bin
```

The last command must end with `wrote cerbios-whiplash.bin`. If it prints an
error instead, do not flash anything:

- `unknown Cerbios build`: not Cerbios 3.1.0 Beta.
- `image too large`: the image has no room left for the loader. Start
  from an unmodified one.

The new image is 256 KiB. If your chip or flasher needs a 512 KiB or 1 MiB
file, add the size and the image is repeated to fill it:
`packer cerbios-pack unpacked cerbios-whiplash.bin 1M`

## 2. Flash it

Flash `cerbios-whiplash.bin` the way you flash Cerbios, to a spare bank if you
have one. Boot it once before adding plugins: it should behave like normal
Cerbios.

## 3. Copy the plugins

Copy the ones you want from the `plugins` folder of `cerbios-whiplash-xbox.zip`
to `E:\Cerbios\Plugins\`, then restart the Xbox. **Do not copy all of them:**
each one takes memory, and on a 64 MB console too many stop some games from
starting.

| You want | Copy |
|---|---|
| Games from a PC or NAS over the network | `netcore.dll`, `netiso.dll` |
| Games and files from a USB stick (in testing) | `usbpad.dll`, `usbdrive.dll`, `fsd.dll`, `fatfsd.dll` (FAT32, exFAT), `ntfsd.dll` (NTFS) or `ext4d.dll` (ext4) |
| F: and G: of the Xbox's own disk readable on a PC (in testing) | `fsd.dll`, `fatfsd.dll` (exFAT) or `ntfsd.dll` (NTFS), and [`dualpart`](https://github.com/turai/cerbios-whiplash/tree/main/apps/dualpart) on the PC |
| USB controllers, and Bluetooth ones (see below) | `usbpad.dll` |
| Headsets on those controllers (in testing) | `usbpad.dll`, `voicepad.dll` |
| Autofire and macros (in testing) | `usbpad.dll`, `padmacro.dll`, and the menu's two files |
| The in-game menu | `overlay.dll`, `gpu.dll` |
| FPS, CPU and GPU figures | `perf.dll`, and the menu's two files (to switch the box in a game) |
| Mods and patches for games | `titlepatch.dll`, `titleoverlay.dll` |
| Need for Speed Underground 2 in 720p (128 MB consoles only, best overclocked) | `needforenhance2.dll` |
| No fan boost when overclocked (**proper cooling only**, see below) | `fanquiet.dll` |
| Crash logs | `crashlog.dll` |
| Temperatures and speeds sent to a PC | `netcore.dll`, `netstats.dll` |
| The picture on a PC, for testing without a display (in testing) | `netcore.dll`, `xdi.dll`, and the viewer from `apps/xdi` |

`ledtest.dll` and `overlaydemo.dll` are examples for developers.

A USB drive can also stay inside the console, on a [fifth USB port](usb-port-5.md) that
you solder on.

> **Warning: only use `fanquiet` with proper cooling.** The single stock fan is
> not enough for an overclocked console without the boost.

### The in-game menu

Also copy `overlay\pad.ovi` to `E:\Cerbios\overlay\`. It is the controller icon.

**Two tabs start games:**

- **FILES:** ISO, CCI and XBE files from the hard disk and from USB drives, which have a
  USB symbol.
- **NETWORK:** the server's images. To see game titles there, copy `overlay.dll`
  and `netiso.dll` from the same build.

**In the lists:**

- Left/right jumps to the previous or next first letter.
- Holding up/down speeds up.
- The last three games you started are kept in both tabs.
- X in NETWORK pins a game to the top (`NETISO_PINS` in `plugins.ini`: title ids,
  or file names).

With hundreds of images, update xvblade too: older versions lose part of the
list.

### Settings and updates

Settings go in `E:\Cerbios\Plugins\plugins.ini`, one `KEY = value` per line.
Some plugins do nothing until they are turned on there (`fanquiet`:
`OCFANBOOST = false`, `voicepad`: `VOICEPAD = True`). The README of the
project lists every plugin's settings.

When you update:

- Replace all the plugins you use at once: the network ones and `usbpad` do not
  work with each other's older versions.
- Make and flash the new BIOS as well (steps 1 and 2, from your **original**
  Cerbios image). With an older one the plugins work, but most write no log.

### Bluetooth controllers

Bluetooth needs a **Modxo built for the Raspberry Pi Pico W** and `usbpad.dll`. It
is still being tested. DualSense and Xbox Series controllers work.

`cerbios-whiplash-modxo-picow.zip` has the Modxo firmware for it. It is only for
the Pico W with the official Pico pinout, not for the plain Pico or other boards.

**It takes the last BIOS bank (the 256 KiB at 0x1C0000):** a BIOS stored
there is overwritten, so move it first.

1. With the Xbox off, hold BOOTSEL on the Pico W while you plug it into the PC.
   It shows up as a USB drive.
2. Copy `modxo_official_picow.uf2` to that drive.
3. If you later flash a `.uf2` made by the PrometheOS packer, copy
   `btpad_radio.uf2` the same way after it.
4. When you install it, put the end with the radio chip (the small metal can),
   not the micro-USB end, very close to the holes in the console's metal IO
   shield. The antenna is at that end. It works with the shield in place, but
   the metal blocks Bluetooth everywhere else.

To pair, turn the Xbox on. For the next 60 seconds, until a controller connects,
hold **Create + PS** on a DualSense, or the pair button on an Xbox Series
controller, until its light flashes fast.

After that, turn the controller on as normal and it should reconnect fast.

## 4. Games over the network (optional)

The PC or NAS and the Xbox must be on the same network.

1. Put your `.iso` or `.cci` files in one folder and start the server from the
   tools zip: `./xvblade -d /path/to/isos`, or on Windows
   `.\xvblade.exe -d D:\isos`. Leave it running.
2. Let UDP port 28842 in through the firewall. Windows asks the first time:
   allow private networks.
3. With `netcore.dll` and `netiso.dll` installed, copy `netbrowse.xbe` to its
   own folder on the Xbox, for example `E:\Apps\netbrowse\`, start it from
   your dashboard, and press A on a game.

If it does not find the server, add `NETISO_SERVER = 192.168.1.10` (the
server's address) to `plugins.ini`.

**TODO:** the Windows and macOS servers are new and have not been tested with
a real Xbox yet. The Linux one has.

`xvbx`, also in the zip, is a **fast** XISO and CCI packer. It makes images
smaller: `./xvbx r game.iso game.cci` (`.\xvbx.exe` on Windows).

For games on the Xbox's own disk, `./xvbx b -m redump xbox` makes a folder for
every image in `redump`, ready to copy: the image, split if it is too large for
the Xbox, and a `default.xbe` that starts it from the dashboard. Add `-c` for
compressed images. `./xvbx` alone lists what else it does.

## If the Xbox does not start properly

- **A plugin is the problem:** turn the Xbox on with the eject button, or use
  PrometheOS's safe mode. That skips all plugins. Then delete the plugin from
  `E:\Cerbios\Plugins\` over FTP. If plugins crash while loading, the next
  start skips them once by itself.
- **The BIOS does not boot at all:** switch to your other bank and flash your
  original Cerbios again.
- `E:\Cerbios\loader.log` says which plugins were loaded.

**Still stuck?**
[Open a new issue](https://github.com/turai/cerbios-whiplash/issues/new/choose)
and attach the `.log` files from `E:\Cerbios\`.
