#pragma once
/* btpad mailbox: Bluetooth pads on a Pico W Modxo, read by usbpad over LPC.
 * Shared by the Modxo module (modxo_modules/btpad, built from patches/) and
 * plugins/usbpad. Byte-wide LPC I/O ports, 0xDEB0..0xDEBF (Modxo's own end
 * at 0xDEAF). No Modxo, or a Modxo without btpad: VERSION reads 0xFF/0xAF
 * garbage, not BTPAD_API_VERSION.
 *
 * Polling, once per ms: read CHANGED; for each bit 0..3 set, write the pad's
 * number to LATCH and read BTPAD_SNAPSHOT bytes from DATA. A pad's snapshot
 * is copied whole at the LATCH write, so it is never torn. */

#define BTPAD_PORT_BASE 0xDEB0
#define BTPAD_API_VERSION 0x01
#define BTPAD_PADS 4

enum {
    BTPAD_VERSION = BTPAD_PORT_BASE + 0, // R: BTPAD_API_VERSION
    BTPAD_CHANGED = BTPAD_PORT_BASE + 1, // R: bits 0-3 pad changed since its last latch, 4-7 pad present
    BTPAD_LATCH = BTPAD_PORT_BASE + 2,   // W: pad 0-3: copy its snapshot for DATA, clear its changed bit
                                         // R: 1 a pad is being connected (not usable yet), 0 none; 0xFF: a Modxo that cannot tell
    BTPAD_DATA = BTPAD_PORT_BASE + 3,    // R: the latched snapshot, a byte per read (0 past its end)
    BTPAD_RUMBLE_PAD = BTPAD_PORT_BASE + 4,   // W: pad 0-3 the next two writes are for
    BTPAD_RUMBLE_LEFT = BTPAD_PORT_BASE + 5,  // W: the XID report's left (big, low) motor 0-255
    BTPAD_RUMBLE_RIGHT = BTPAD_PORT_BASE + 6, // W: right (small, high) motor 0-255; sends both
    BTPAD_STATE = BTPAD_PORT_BASE + 7,   // R: BTPAD_STATE_*; W: a BTPAD_CMD_*
    BTPAD_LOG = BTPAD_PORT_BASE + 8,     // R: next byte of Modxo's btpad log text, 0 when empty
    // sound (a DualSense's microphone and output, for voicepad)
    BTPAD_AUDIO_PAD = BTPAD_PORT_BASE + 9,      // W: pad 0-3 the AUDIO ports below are for
    BTPAD_AUDIO_STATE = BTPAD_PORT_BASE + 10,   // R: BTPAD_AUDIO_* of that pad (0xFF: Modxo without sound); W: a BTPAD_AUDIO_CMD_*
    BTPAD_AUDIO_MIC = BTPAD_PORT_BASE + 11,     // R: its oldest microphone frame: the length (0: none), then the bytes
    BTPAD_AUDIO_SPEAKER = BTPAD_PORT_BASE + 12, // W: a frame for its output, BTPAD_SPEAKER_FRAME bytes, sent once whole
    // a DualSense's light bar
    BTPAD_LIGHT_PAD = BTPAD_PORT_BASE + 13,     // W: pad 0-3 the next three LIGHT writes are for; | BTPAD_LIGHT_OWN: back to
                                                // its player's colour. R: 1; 0xFF: a Modxo that cannot set it (writes do nothing)
    BTPAD_LIGHT = BTPAD_PORT_BASE + 14,         // W: red, green, blue, 0-255; the third sets it
};
#define BTPAD_LIGHT_OWN 0x80

// BTPAD_STATE read
#define BTPAD_STATE_RADIO 0x01      // the radio and Bluetooth stack are up
#define BTPAD_STATE_PAIRING 0x02    // new pads are being looked for (window open)
#define BTPAD_STATE_FAKE 0x04       // test mode: pad 0 is a scripted fake
#define BTPAD_STATE_FAILED 0x08     // the radio failed to start (see the log)
#define BTPAD_STATE_BONDS(s) ((s) >> 4)  // paired pads stored, 0-8 (15: unknown)

// BTPAD_STATE write
#define BTPAD_CMD_PAIR 0x01         // look for new pads for 60 s (also opens at every power-on)
#define BTPAD_CMD_PAIR_STOP 0x02
#define BTPAD_CMD_FAKE_ON 0x10
#define BTPAD_CMD_FAKE_OFF 0x11
#define BTPAD_CMD_FORGET_ALL 0x20   // drop every stored pairing (and disconnect)
#define BTPAD_CMD_FORGET 0x24       // | pad (0-3): drop that connected pad's pairing (and disconnect it)
#define BTPAD_CMD_IDLE 0x40         // | minutes (0-63): turn a pad off after that long untouched; 0 never (default 10)

/* Snapshot: flags, then bytes 2..19 of the original gamepad's 20-byte input
 * report (the 00 14 header left out). */
#define BTPAD_SNAPSHOT 19
#define BTPAD_FLAG_PRESENT 0x01
#define BTPAD_FLAG_GUIDE 0x02       // PS button
#define BTPAD_FLAG_BATTERY 0x04     // bits 4-7 hold the battery, 0-10 (tenths)
#define BTPAD_BATTERY(flags) ((flags) >> 4)

/* Reserved in a Pico W btpad build: the last 256 KB bank of its 2 MB flash
 * holds the radio's firmware and, in its last 8 KB, the stored pairings.
 * Modxo refuses erases and writes there. */
#define BTPAD_FLASH_RESERVED 0x1C0000
#define BTPAD_FLASH_PAIRINGS 0x1FE000

/* Sound. A DualSense carries it over Bluetooth inside HID reports, as Opus
 * (CELT): its microphone in input report 0x31 (one 10 ms frame, 48 kHz mono,
 * per report, once asked for with report 0x32), its output (headphones or
 * speaker) in output report 0x36 (one 200-byte frame, 48 kHz stereo). Modxo
 * only moves the frames; voicepad codes them on the Xbox.
 *
 * Microphone: write the pad to AUDIO_PAD, read AUDIO_MIC: the oldest frame's
 * length, then that many bytes; the frame is gone once its length is read.
 * Output: write the pad to AUDIO_PAD, then BTPAD_SPEAKER_FRAME bytes to
 * AUDIO_SPEAKER when AUDIO_STATE says there is room. */
#define BTPAD_MIC_FRAME_MAX 80
#define BTPAD_SPEAKER_FRAME 200

// BTPAD_AUDIO_STATE read (bit 7 is never set)
#define BTPAD_AUDIO_DUALSENSE 0x01     // the pad is a DualSense (it has sound)
#define BTPAD_AUDIO_HEADPHONES 0x02    // headphones or a headset in its jack
#define BTPAD_AUDIO_HEADSET_MIC 0x04   // ... with a microphone
#define BTPAD_AUDIO_MUTE_BUTTON 0x08   // its mute button is held
#define BTPAD_AUDIO_SPEAKER_FREE(s) (((s) >> 4) & 3)  // output frames Modxo has room for, 0-3
#define BTPAD_AUDIO_MIC_WAITING 0x40   // a microphone frame waits

// BTPAD_AUDIO_STATE write
#define BTPAD_AUDIO_CMD_MIC_ON 0x01    // the pad sends its microphone
#define BTPAD_AUDIO_CMD_MIC_OFF 0x02
#define BTPAD_AUDIO_CMD_MUTE_LIGHT_ON 0x03
#define BTPAD_AUDIO_CMD_MUTE_LIGHT_OFF 0x04
