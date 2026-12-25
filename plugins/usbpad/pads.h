#pragma once
/* The kinds of devices host.c knows, and each one's translation into the
 * original gamepad's reports (pads.c). Called with interrupts off. */
#include "usbpad.h"

enum {
    PAD_NONE,     // not a pad: left alone
    PAD_HUB,
    PAD_XID,      // an original Xbox pad (its reports already are the gamepad's)
    PAD_X360,     // a wired Xbox 360 pad (and XInput clones)
    PAD_HID,      // a HID gamepad with a known layout (pads.c)
    PAD_DS4,      // DualShock 4 (and what poses as one: the Hunter 360 dongle on the Xbox)
    PAD_DS5,      // DualSense (and the Edge)
    PAD_GIP,      // an Xbox One / Series pad over USB (GIP)
};

typedef struct PadState {
    bool led_sent;
    bool hunter;         // XID: the OG Hunter's dongle (host.c)
    u8 setup;            // DualSense: 0 nothing sent, 1 its own lights released, 2 the player's shown; GIP: packets sent, up to GIP_SET_UP
    u8 player;
    int light_sent;      // DualSense: light_colour() as last sent
    u8 gip_seq;          // GIP: the next packet's sequence number
    struct { bool due; u8 client, command, sequence, length; } gip_ack;  // GIP: a packet that wants an acknowledgement
    bool gip_heard;      // GIP: an input or status packet came since the last power-on
    u8 gip_wake;         // GIP: set: host_thread suspends and resumes its port (it is off); 0x80: done
    u8 gip_wakes;        // GIP: how many times that was asked
    u16 gip_wait;        // GIP: pending-output calls (~1 ms) since the last power-on
    u8 audio_sent;       // DualSense: the jack routing and mute light last sent (0xFF: none yet)
    bool sound;          // Series, 360: the pad has a headset interface (host.c)
    // GIP: the headset in the pad's jack, a second device behind the pad
    u8 hs_client;        // its number in packets' flags (0: none)
    bool hs_on;          // host.c wants its sound (a Communicator is in)
    u8 hs_step, hs_tries;
    u8 hs_sequence;      // of the sound packets (they count on their own)
    bool hs_volume;      // it sent its volume: started
    u8 hs_in, hs_out;    // sound formats (gip_format)
    u32 hs_ms;
} PadState;

/* A Series pad's headset (GIP sound). gip_format: a format's rate and channels;
 * gip_sound_header: writes an output packet's header for bytes of samples,
 * returns its length; gip_sound_in: a packet from the sound endpoint. */
#define GIP_SET_UP 4       // setup: powered on and told what xpad tells it
#define GIP_SOUND_READY 6  // hs_step: formats agreed, the streams may run
u32 gip_format(u8 format, u32 *channels);
u32 gip_sound_header(PadState *state, u8 *out, u32 bytes);
void gip_sound_in(PadState *state, int player, const u8 *data, u32 length, Pad *pad);
void gip_note(void);  // the GIP packets logged so far, into usbpad.log (host_thread)
int pad_kind(u16 vendor, u16 product, u8 klass, u8 subclass, u8 protocol);
const char *pad_name(int kind);
void pad_start(int kind, PadState *state, Pad *pad);
// A report from the device: updates pad->report (and its serial on a change).
void pad_input(int kind, PadState *state, const u8 *data, u32 length, Pad *pad);
// The title's rumble for the device; returns the length written to out (0: none).
u32 pad_output(int kind, PadState *state, const Pad *pad, u8 *out);
// Anything else the device should be sent (the 360's player LED, the DualSense's
// light bar, jack routing and mute light); 0: nothing. player: the front port.
u32 pad_pending_output(int kind, PadState *state, int player, Pad *pad, bool mute_light, u8 *out);
