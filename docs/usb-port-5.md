# The fifth USB port

The Xbox's chipset (MCPX) has a fifth USB port that no console brings out. With a
socket soldered on, `usbpad` and `usbdrive` use it for a USB drive that stays
inside the console, and all four controller ports stay free. It needs no setting.

It works on a 1.0 and a 1.6 (one console each, with a USB stick).

- **For USB drives and hubs only.** Controllers do not work on it (yet).
- It is as slow as the other ports: about 1 MB/s.
- One drive at a time: if there is one here and one in a controller port when the
  Xbox starts, this one is used.

> **Only for people who solder small parts.** A wire on the wrong point can destroy
> the console. Measure every point first, with the power off.

## Where to solder

Each data line has a 15 kOhm resistor to ground on the board. Solder to the end that
is **not** ground.

| Console | D+ | D- | |
|---|---|---|---|
| 1.0 | R7A1 | R6A2 | works |
| 1.4 | R7A5 | R6A5 | from the schematic only. R7A1 is another part here |
| 1.6 | R7E13 | R7E14 | works |

The other versions have not been looked at: the numbers differ from board to board.

5 V and ground come from the LPC header (J7D1) on all of them: **pin 6 is 5 V, pin 2 is
ground**.

- Put a **22 ohm resistor** in each data line. The other four ports have them too.
- Put a **fuse** in the 5 V wire, about 500 mA for a stick. A USB hard disk needs more
  than that: give it its own supply.
- A short from 5 V to ground trips the power supply's protection: the Xbox simply does
  not turn on until it is gone.
- **On a 1.6, this 5 V is always on.** It is the power supply's 5 V standby, so what is
  plugged in there has power for as long as the console is plugged into the wall, also when
  the Xbox is off.
- Keep the two data wires short and twisted together.
- **Insulate the resistors** (heat-shrink) and hold the cable in place. A stiff cable can
  push the two together when you plug something in, and nothing on the port works then.

The socket (type A) seen from the front, with its contacts at the top, from left to
right: ground, D+, D-, 5 V.

## Check it before you plug something in

With the power off and nothing in the socket:

| From the socket's | To | Must be |
|---|---|---|
| D+ | its resistor on the board | 22 ohm |
| D- | its resistor on the board | 22 ohm |
| D+ | D- | about 30 kOhm |
| 5 V | LPC pin 6 | about 0 ohm (the fuse adds a little) |
| 5 V | ground, D+, D- | no short |

Do this with ready-made cables as well. One had 5 V and a data line exchanged inside
its plug.

## If the drive does not show up

Look in `E:\Cerbios\usbpad.log`, where this port is "front port 5". The logs need the
current BIOS image.

- **"front port 5: no answer":** the drive is seen, but the wiring is wrong. With "low
  speed" at the end of the line, D+ and D- are swapped or touch each other. Neither does
  harm. Else check every contact again.
- **"transfer failed":** the drive was found, but data arrives broken. A bad contact, or
  the data wires touch now and then.
- **Nothing about front port 5:** no 5 V, or a data wire has no contact.
- **"USB1 did not start" or "the title runs USB1 itself":** please open an issue. The
  second one means that a game uses this port, which has not been seen so far.
