# Modxo with Bluetooth pads (Pico W)

Team Resurgent's Modxo at a pinned revision plus `patches/`, built by
`build.sh`. The `official_picow` board is the official Pico pinout on a Pico W,
with **btpad**: the Pico W's radio runs a Bluetooth HID host (BTstack), and
pads reach the Xbox through an LPC mailbox at ports 0xDEB0–0xDEBF
([btpad_mailbox.h](btpad_mailbox.h)), read by the usbpad plugin.

**Status: testing, not yet stable.** The DualSense works on hardware: pairing,
reconnect, input, rumble, turning it off, and full games with no freeze.
The Xbox Series pad (Bluetooth LE, HID over GATT) works on hardware too:
pairing, reconnect (also after the console was off), input, rumble, IGR,
games. It reports about every 15 ms on a 7.5 ms link (the shortest LE has).
Its battery level (Battery Service) goes to the Xbox in tenths, first about 4 s after it connects.

```
./build.sh                 # -> build/out/modxo_official_picow.uf2 (+ .txt: upstream revision, patches)
./build.sh official_pico   # any other board, without btpad
./build.sh export          # after committing changes in build/src: rewrite patches/
```

## Flash layout (2 MB Pico W)

| Offset | What |
|---|---|
| 0x000000 | Modxo (≈146 KB; its settings at 0x3E000/0x3F000) |
| 0x040000–0x0FFFFF | PrometheOS bootloader and OS |
| 0x100000–0x1BFFFF | BIOS banks 1–3 (256 KB each) |
| **0x1C0000–0x1FFFFF** | **btpad: the radio firmware (≈235 KB), pairings in the last 8 KB** |

The last bank is no longer a BIOS bank. Flashing the .uf2 overwrites it, and
Modxo then refuses PrometheOS's erases and writes there. A 1 MB BIOS can't go
in the 0x100000 slot either.

## Design notes

- Upstream is pinned at Modxo `edb0843`. The patches add `MODXO_NO_SDCARD`,
  `MODXO_NO_LEDSTRIP`, `MODXO_NO_LCD` and the
  `official_picow` board with the btpad module. The variant ID stays `OFFICIAL_PICO`, so
  PrometheOS sees a chip it knows.
- On a Pico W, GPIO25 (the stock status LED) is the radio's SPI chip-select, so the LED
  is driven through the radio.
- Modxo runs as `copy_to_ram`, so BTstack's code is in RAM too. To make room, this
  build leaves out the SD card handler, the RGB LED strips (ws2812, ~8 KB) and the
  LCD (legacy_display, ~9 KB): a Pico W Modxo drives no LED strip and no LCD. Each
  is one line in `boards/official_picow.cmake` (`MODXO_NO_SDCARD`, `MODXO_NO_LEDSTRIP`,
  `MODXO_NO_LCD`); other boards keep all three. With RAM 2 KB from full (before the
  strips and LCD went), adding the Series pad's battery reading made its stick read
  stuck up: keep some RAM free.
- Core 1 serves LPC and never waits on core 0. Core 0, idle in stock Modxo, runs the
  radio, starting 5 s after the first Xbox power-on. The clock stays at 266 MHz until the
  Xbox turns off.
- Pads: DualSense over Classic, Xbox Series pads over LE (HID over GATT). Bluetooth slot
  n takes front port n, or the next free one: a wired pad always has the port it is
  plugged into.
- Sound (DualSense; for the voicepad plugin): Modxo only moves Opus frames.
  Microphone frames (tagged 0x31 reports, 71 bytes, once report 0x32 turns the microphone
  on) queue 4 per pad; output frames from the Xbox (200 bytes) queue 3 per pad and go out
  in 0x36 reports (398 bytes; BTstack's `hid_host_send_report` takes reports over 255
  bytes with `patches/btstack/`, applied by `build.sh` to the SDK's BTstack). Outputs go
  one at a time, 4 ms apart: setup, microphone on/off, mute light, sound, rumble. The
  Xbox codes the frames (voicepad). RAM left after this: about 5 KB.

## Where to put the Pico W

It works with the console's metal IO shield in place, but put the end with the
radio chip (the small metal can), not the micro-USB end, very close to the
shield's holes. The antenna is at that end. Metal blocks Bluetooth, and the holes
are where it gets out.

## Testing, in order

1. **LPC path without the radio:** put `USBPAD_BTFAKE=True` in `E:\Cerbios\Plugins\plugins.ini`.
   Modxo then plays a scripted pad as Bluetooth player 1 (front port 1): the
   d-pad walks around, A toggles every second, and the left stick goes round a
   square. Check it in the dashboard or a game. `usbpad.log` shows
   `Modxo Bluetooth pads: ...` and Modxo's own lines as `modxo: ...`.
2. **Radio:** the Pico W's LED lights when the radio is up and blinks while
   pairing is open (60 s after every power-on, until a pad connects).
3. **DualSense:** while the LED blinks, hold **Create + PS** until the light
   bar double-blinks. It connects and shows the player LED. Afterwards a press
   of **PS** reconnects it.

The `modxo:` lines in `usbpad.log` show what the radio side did. With USB
plugged in, the same lines appear on the Pico's USB serial.

## Using the pads

- **Pair:** pairing is open for 60 s after each Xbox power-on, and closes as soon as any pad connects (already paired ones too): pair a new pad before turning on the others.
  - DualSense: hold **Create + PS** until the light bar double-blinks.
  - Xbox Series pad (Bluetooth LE): hold its **pair button** (top, by the USB port)
    until the Xbox button flashes fast.
  - Afterwards a paired pad reconnects with its Guide/PS button.
- **Turn a pad off:** hold **PS + Options** (Xbox pad: **Xbox + Menu**) for 1 s. Modxo drops the
  Bluetooth link and the pad powers down, as DS4Windows does it. Press **PS**
  to reconnect.
- **Idle:** a pad nobody touches is turned off the same way after 10 minutes.
  `USBPAD_BTIDLE = <minutes>` in `plugins.ini` changes that (0–63, 0 = never);
  usbpad sends it to Modxo at every boot (`BTPAD_CMD_IDLE | minutes`).
- **Rumble:** the game's strength goes to the DualSense one to one (Xbox left,
  heavy motor to its left). `USBPAD_RUMBLE = <percent>` (100–400) multiplies it,
  capped at full: light rumble grows most. The Xbox pad takes 0–100, scaled
  from the same 0–255.
- Xbox pad buttons: Menu is Start, View is Back, LB is White, RB is Black.
  Share does nothing yet.
- A pad that drops out looks unplugged to the game, so games show their own
  "reconnect your controller" message.

## Debugging

- `#define BTPAD_HCI_DUMP` in `modxo_modules/btpad/btstack_config.h` prints
  every HCI packet and BTstack log line on the Pico's USB serial.
- The Xbox serial port (kernel debugger) is now optional and off by default
  on this board. Upstream Modxo shows the Xbox a SuperIO/16550 port, and skips
  its reset at Xbox off, whenever a terminal holds the USB serial port open
  (DTR). With btpad that went wrong: while a PC captured the log, an IGR left
  the port visible, the Xbox kernel found it and waited for a debugger (black
  screen, no network). The port is also served from core 1 through TinyUSB,
  which core 0 uses for the log: one capture ended in a core 0 deadlock
  (`mutex_enter_block_until`) and another in a crash (2026-12-17). To use it,
  type `kdserial on` in the terminal (until the Pico restarts; `kdserial off`
  ends it). The Xbox kernel then talks to it in the Windows kernel debugger
  protocol. With it off, the Pico resets at Xbox off as usual, so a log
  capture has to reopen the port after each power cycle.
- With the Pico on a PC's USB, setting the port to 1200 baud
  (`stty -F /dev/ttyACM0 1200`) reboots it into BOOTSEL for the next .uf2:
  no button needed. Only do that while the Xbox is off or in PrometheOS: a
  Modxo restart maps the bootloader bank under a running BIOS.
- A core 0 hang (2 s without coming round its loop) is caught by an NMI. The
  next start logs `previous run hung: … pc …`. Map the address with
  `arm-none-eabi-addr2line -e build/official_picow/modxo_official_picow.elf`.
