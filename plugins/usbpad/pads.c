// Translations into the original Xbox gamepad's input report:
//   0: 0, 1: 20 (length)
//   2: digital buttons: 01 up, 02 down, 04 left, 08 right, 10 Start, 20 Back,
//      40 left stick, 80 right stick
//   3: 0
//   4..11: analog buttons A, B, X, Y, Black, White, left trigger, right trigger
//   12..19: sticks, s16: left X, left Y, right X, right Y (Y positive up)
// and from its output report (00 06, left motor u16, right motor u16).
//
// The 360 pad and the dongle have bumpers where the original has White and
// Black: LB is White, RB is Black. Neither has pressure-sensitive face
// buttons: pressed is 0xFF.
#include "pads.h"
#include "../ini.h"

int pad_kind(u16 vendor, u16 product, u8 klass, u8 subclass, u8 protocol)
{
    if (klass == 0x58 && subclass == 0x42) return PAD_XID;
    if (klass == 0xFF && subclass == 0x5D && protocol == 0x01) return PAD_X360;
    if (klass == 0xFF && subclass == 0x47 && protocol == 0xD0) return PAD_GIP;
    if (vendor == 0x2563 && product == 0x0526 && klass == 3) return PAD_HID;  // ShanWan "Android GamePad" (Hunter 360 dongle)
    // DualShock 4 v1 and v2. The Hunter 360's dongle comes up as a v1 on the Xbox.
    if (vendor == 0x054C && (product == 0x05C4 || product == 0x09CC) && klass == 3) return PAD_DS4;
    if (vendor == 0x054C && (product == 0x0CE6 || product == 0x0DF2) && klass == 3) return PAD_DS5;  // DualSense, Edge
    return PAD_NONE;
}

const char *pad_name(int kind)
{
    switch (kind) {
    case PAD_HUB: return "hub";
    case PAD_XID: return "Xbox pad";
    case PAD_X360: return "360 pad";
    case PAD_HID: return "HID pad";
    case PAD_DS4: return "DualShock 4";
    case PAD_DS5: return "DualSense";
    case PAD_GIP: return "XO/XS pad";
    default: return "not a pad";
    }
}

void pad_start(int kind, PadState *state, Pad *pad)
{
    (void)kind;
    *state = (PadState){ .audio_sent = 0xFF };
    pad->audio = 0;
    pad->battery = 0;
    for (int i = 0; i < 20; i++) pad->report[i] = 0;
    pad->report[1] = 20;
    pad->report_serial++;
}

static void set_report(Pad *pad, const u8 *report)
{
    u8 shaped[20];
    for (int i = 0; i < 20; i++) shaped[i] = report[i];
    sticks_shape((int)(pad - pads), shaped);
    report = shaped;
    bool same = true;
    for (int i = 0; i < 20; i++) same &= pad->report[i] == report[i];
    if (same) return;
    for (int i = 0; i < 20; i++) pad->report[i] = report[i];
    pad->report_serial++;
}

static void put16(u8 *at, int value)
{
    at[0] = (u8)value;
    at[1] = (u8)(value >> 8);
}

// Each player's dead and anti-dead zone in percent; -1: not set. shared: set for all
// ports in the ini, so a port cannot go back to "not set".
static volatile int zones[PLAYERS][2] = { { -1, -1 }, { -1, -1 }, { -1, -1 }, { -1, -1 } };
static bool shared[2];

// Settings: none set leaves the sticks as they were (8-bit pads keep axis8's
// own dead zone). Either set: axis8's goes, and the port's sticks are shaped here.
static bool shaping(int player) { return zones[player][0] >= 0 || zones[player][1] >= 0; }

// USBPAD_LIGHT: every 22.5 degrees of hue, full on.
static const int rainbow[LIGHTS] = {
    0xFF0000, 0xFF6000, 0xFFBF00, 0xDFFF00, 0x80FF00, 0x20FF00, 0x00FF40, 0x00FF9F,
    0x00FFFF, 0x009FFF, 0x0040FF, 0x2000FF, 0x8000FF, 0xDF00FF, 0xFF00BF, 0xFF0060,
};
static volatile int lights[PLAYERS];  // by front port

int light_point(int front, int steps)
{
    if (steps) lights[front] = (lights[front] + steps + LIGHTS + 1) % (LIGHTS + 1);
    return lights[front];
}

int light_colour(int front)
{
    int point = lights[front];
    return point ? rainbow[point - 1] : -1;
}

void pads_settings(void)
{
    static const char *const keys[2] = { "USBPAD_DEADZONE", "USBPAD_ANTIDEADZONE" };
    char *ini = ini_load();
    for (int which = 0; which < 2; which++) {
        ULONG n;
        shared[which] = ini_number(ini_value(ini, keys[which]), &n);
        for (int front = 0; front < PLAYERS; front++) {
            if (!ini_number(ini_port_value(ini, keys[which], front), &n)) continue;
            zones[(front + 2) & 3][which] = n > 90 ? 90 : (int)n;
        }
    }
    for (int front = 0; front < PLAYERS; front++) {
        ULONG n = 0;
        ini_number(ini_port_value(ini, "USBPAD_LIGHT", front), &n);
        lights[front] = n > LIGHTS ? 0 : (int)n;
    }
    ini_free(ini);
    for (int front = 0; front < PLAYERS; front++) {
        const volatile int *z = zones[(front + 2) & 3];
        if (z[0] >= 0 || z[1] >= 0)
            note("port %u sticks: dead zone %u%%, anti-dead zone %u%%", (ULONG)front + 1, (ULONG)(z[0] < 0 ? 0 : z[0]),
                 (ULONG)(z[1] < 0 ? 0 : z[1]));
    }
}

int sticks_zone(int player, int which, int steps)
{
    int percent = zones[player][which], low = shared[which] ? 0 : -1;  // below 0: not set, as without the key
    if (!steps) return percent;
    percent += steps;
    if (percent < low) percent = low;
    if (percent > 90) percent = 90;
    return zones[player][which] = percent;
}

static u32 isqrt(u32 v)
{
    u32 r = 0, bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* Radial, per stick: within the dead zone the stick is centred; past it the
 * distance is rescaled so it starts at the anti-dead zone (0 if unset) and
 * reaches full at full, direction kept. The anti-dead zone jumps past the
 * game's own dead zone, so the smallest move already counts. */
void sticks_shape(int player, u8 *r)
{
    if (!shaping(player)) return;
    int dz = zones[player][0], adz = zones[player][1];
    dz = dz < 0 ? 0 : dz * 32767 / 100, adz = adz < 0 ? 0 : adz * 32767 / 100;
    for (int at = 12; at <= 16; at += 4) {
        int x = (short)(r[at] | r[at + 1] << 8), y = (short)(r[at + 2] | r[at + 3] << 8);
        u32 m = isqrt((u32)(x * x) + (u32)(y * y));
        if (!m || m >= 32767) continue;  // at or past full (corners reach ~46000): left as is
        int out;
        if ((int)m <= dz) out = 0;
        else {
            int mm = m > 32767 ? 32767 : (int)m;
            out = adz + (mm - dz) * (32767 - adz) / (32767 - dz);
        }
        x = x * out / (int)m;
        y = y * out / (int)m;
        put16(r + at, x > 32767 ? 32767 : x < -32768 ? -32768 : x);
        put16(r + at + 2, y > 32767 ? 32767 : y < -32768 ? -32768 : y);
    }
}

// A 0..255 axis (128 centre) as s16, with a dead zone for pads that do not
// rest exactly in the middle.
static int axis8(const Pad *pad, u8 value, bool invert)
{
    int v = (int)value - 128;
    if (!shaping((int)(pad - pads)) && v >= -8 && v <= 8) return 0;
    v = v * 258;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return invert ? (v == -32768 ? 32767 : -v) : v;
}

static void gip_record(bool out, const u8 *d, u32 length);

static void from_360(PadState *state, const u8 *d, u32 length, Pad *pad)
{
    if (length >= 3 && d[0]) gip_record(false, d, length);
    if (length >= 3 && d[0] == 0x08 && d[1] == 3 && state->sound) {  // what is plugged into it: 01 chatpad, 02 headset
        pad->audio = d[2] & 0x02 ? PADAUDIO_USB | PADAUDIO_HEADPHONES | PADAUDIO_HEADSET_MIC : 0;
        return;
    }
    if (length < 14 || d[0] != 0 || d[1] < 14) return;  // 01: LED status, 03: rumble status
    u16 buttons = d[2] | d[3] << 8;
    u8 r[20] = { 0, 20 };
    r[2] = (u8)buttons;  // the d-pad, Start, Back and the stick clicks are in the same order
    r[4] = buttons & 0x1000 ? 0xFF : 0;  // A
    r[5] = buttons & 0x2000 ? 0xFF : 0;  // B
    r[6] = buttons & 0x4000 ? 0xFF : 0;  // X
    r[7] = buttons & 0x8000 ? 0xFF : 0;  // Y
    r[8] = buttons & 0x0200 ? 0xFF : 0;  // Black: RB
    r[9] = buttons & 0x0100 ? 0xFF : 0;  // White: LB
    r[10] = d[4];
    r[11] = d[5];
    for (int i = 0; i < 8; i++) r[12 + i] = d[6 + i];
    pad->guide = buttons & 0x0400;
    set_report(pad, r);
}

/* Xbox One / Series pads over USB speak GIP (as Linux's xpad): packets
 * start with command, flags, sequence, length. It sends nothing until
 * powered on (05 20 seq 01 00). Input, command 20:
 *   4: 04 Menu, 08 View, 10 A, 20 B, 40 X, 80 Y
 *   5: 01 up, 02 down, 04 left, 08 right, 10 LB, 20 RB, 40 left stick, 80 right stick
 *   6..9: LT, RT (0..1023), 10..17: LX, LY, RX, RY (s16, Y positive up)
 * Command 07 is the Guide button (4: 01); a packet with flag 10
 * wants an ack. The flags' low 4 bits number the device: 0 the pad, others
 * what is plugged into it (the headset in its jack).
 *
 * The headset (as Linux's xone): command 08 agrees on the sound formats (02 in
 * out) and sets volumes (03), command 60 carries samples on the isochronous
 * endpoints: 2 bytes of flow control, then the microphone; output packets are
 * samples only, one a millisecond. */
/* The first GIP packets each way (input reports only the first few), and a 360
 * pad's status packets, for usbpad.log: written from host_poll, written out by gip_note. */
#define GIP_LOG 96
static struct { u32 ms; u8 out, length, b[8]; } gip_log[GIP_LOG];
static volatile u32 gip_logged;
static u32 gip_inputs;

static void gip_record(bool out, const u8 *d, u32 length)
{
    if (!out && d[0] == 0x20 && ++gip_inputs > 3) return;
    u32 n = gip_logged;
    if (n >= GIP_LOG) return;
    gip_log[n].ms = KeTickCount;
    gip_log[n].out = out;
    gip_log[n].length = (u8)length;
    for (u32 i = 0; i < 8; i++) gip_log[n].b[i] = i < length ? d[i] : 0;
    gip_logged = n + 1;
}

void gip_note(void)
{
    static u32 done;
    while (done < gip_logged) {
        const u8 *b = gip_log[done].b;
        note("pad %s %u ms: %02x %02x %02x %02x %02x %02x %02x %02x (%u bytes)", gip_log[done].out ? "out" : "in ",
             (ULONG)gip_log[done].ms, (ULONG)b[0], (ULONG)b[1], (ULONG)b[2], (ULONG)b[3], (ULONG)b[4], (ULONG)b[5],
             (ULONG)b[6], (ULONG)b[7], (ULONG)gip_log[done].length);
        done++;
    }
}

static void gip_headset_gone(PadState *state, Pad *pad)
{
    state->hs_client = state->hs_step = 0;
    pad->audio = 0;
}

static void gip_headset_here(PadState *state, u8 client, Pad *pad)
{
    if (!state->sound) return;
    state->hs_client = client;
    state->hs_step = 0;
    pad->audio = PADAUDIO_USB | PADAUDIO_HEADPHONES | PADAUDIO_HEADSET_MIC;
}

// Packets of what is plugged into the pad.
static void from_gip_headset(PadState *state, u8 client, const u8 *d, u32 length, Pad *pad)
{
    if (length >= 4 && d[0] == 0x02) gip_headset_here(state, client, pad);  // announce
    else if (length >= 5 && d[0] == 0x03) {  // status
        if (!(d[4] & 0x80)) {
            if (client == state->hs_client) gip_headset_gone(state, pad);
        } else if (!state->hs_client && !state->hs_step) gip_headset_here(state, client, pad);
    } else if (length >= 7 && d[0] == 0x08 && client == state->hs_client) {
        if (d[4] == 0x03) state->hs_volume = true;
        if (d[4] != 0x02 || state->hs_step != 2 || !gip_format(d[5], NULL) || !gip_format(d[6], NULL)) return;
        // the formats it takes: ours, or its own, asked for next
        bool same = d[5] == state->hs_in && d[6] == state->hs_out;
        state->hs_in = d[5];
        state->hs_out = d[6];
        state->hs_step = same ? 3 : 1;
    }
}

u32 gip_format(u8 format, u32 *channels)
{
    static const u8 khz[8] = { 8, 12, 16, 20, 24, 32, 40, 48 };  // 1, 2: 8 kHz mono, stereo; and so on
    if (format < 1 || format > 16) return 0;
    if (channels) *channels = format & 1 ? 1 : 2;
    return khz[(format - 1) / 2] * 1000u;
}

u32 gip_sound_header(PadState *state, u8 *out, u32 bytes)
{
    if (!++state->hs_sequence) state->hs_sequence = 1;
    out[0] = 0x60;
    out[1] = (u8)(0x20 | state->hs_client);
    out[2] = state->hs_sequence;
    if (bytes < 0x80) {
        out[3] = (u8)bytes;
        return 4;
    }
    // 7 bits a byte, and the header's length even: a third length byte of 0
    out[3] = (u8)(bytes | 0x80);
    out[4] = (u8)(bytes >> 7 | 0x80);
    out[5] = 0;
    return 6;
}

static void from_gip(PadState *state, const u8 *d, u32 length, Pad *pad);

void gip_sound_in(PadState *state, int player, const u8 *d, u32 length, Pad *pad)
{
    while (length >= 4 && d[0]) {  // zeros fill the rest of a microphone packet
        u32 size = 0, at = 3, shift = 0;
        do size |= (d[at] & 0x7Fu) << shift, shift += 7;
        while (d[at++] & 0x80 && at < length && shift < 21);
        if (size > length - at) return;
        if (d[0] == 0x60) {
            u32 channels, hz = gip_format(state->hs_in, &channels);
            const USBPAD_VOICE *v = voice;
            if (v && hz && size > 2)
                v->pad_mic(player, (const short *)(d + at + 2), (size - 2) / (2 * channels), channels, hz);
        } else from_gip(state, d, at + size, pad);
        d += at + size;
        length -= at + size;
    }
}

static void from_gip(PadState *state, const u8 *d, u32 length, Pad *pad)
{
    if (length) gip_record(false, d, length);
    if (length >= 4 && d[1] & 0x10 && d[3] < 0x80) {
        state->gip_ack.client = d[1] & 0x0F;
        state->gip_ack.command = d[0];
        state->gip_ack.sequence = d[2];
        state->gip_ack.length = d[3];
        state->gip_ack.due = true;
    }
    if (length >= 4 && d[1] & 0x0F) {
        from_gip_headset(state, d[1] & 0x0F, d, length, pad);
        return;
    }
    if (length >= 4 && d[0] == 0x02) {  // announce: it (re)started, power it on again
        state->setup = 0;
        gip_headset_gone(state, pad);
        return;
    }
    if (d[0] == 0x20 || d[0] == 0x03) state->gip_heard = true;
    if (length >= 5 && d[0] == 0x07) {
        pad->guide = d[4] & 0x01;
        return;
    }
    if (length < 18 || d[0] != 0x20) return;
    u8 r[20] = { 0, 20 };
    r[2] = d[5] & 0x0F;  // the d-pad, in the same order
    if (d[4] & 0x04) r[2] |= 0x10;  // Menu: Start
    if (d[4] & 0x08) r[2] |= 0x20;  // View: Back
    if (d[5] & 0x40) r[2] |= 0x40;
    if (d[5] & 0x80) r[2] |= 0x80;
    r[4] = d[4] & 0x10 ? 0xFF : 0;  // A
    r[5] = d[4] & 0x20 ? 0xFF : 0;  // B
    r[6] = d[4] & 0x40 ? 0xFF : 0;  // X
    r[7] = d[4] & 0x80 ? 0xFF : 0;  // Y
    r[8] = d[5] & 0x20 ? 0xFF : 0;  // Black: RB
    r[9] = d[5] & 0x10 ? 0xFF : 0;  // White: LB
    r[10] = (u8)((d[6] | d[7] << 8) >> 2);
    r[11] = (u8)((d[8] | d[9] << 8) >> 2);
    for (int i = 0; i < 8; i++) r[12 + i] = d[10 + i];
    set_report(pad, r);
}

// ShanWan "Android GamePad" (2563:0526): the Hunter 360 dongle as it comes up
// on a PC (on the Xbox it poses as a DualShock 4). Report 7, as captured:
//   1 LX, 2 LY, 3 RX, 4 RY (0..255, Y 0 = up), 5 hat (0 up, clockwise, 8+ none),
//   6: 01 A, 02 B, 08 X, 10 Y, 40 LB, 80 RB
//   7: 04 Back, 08 Start, 20 left stick, 40 right stick (01/02: the triggers, digital)
//   8 RT, 9 LT
static void from_shanwan(const u8 *d, u32 length, Pad *pad)
{
    if (length < 10 || d[0] != 7) return;
    static const u8 hat[8] = { 0x01, 0x09, 0x08, 0x0A, 0x02, 0x06, 0x04, 0x05 };  // up, up-right, ...
    u8 r[20] = { 0, 20 };
    u8 h = d[5] & 0x0F;
    r[2] = h < 8 ? hat[h] : 0;
    if (d[7] & 0x08) r[2] |= 0x10;  // Start
    if (d[7] & 0x04) r[2] |= 0x20;  // Back
    if (d[7] & 0x20) r[2] |= 0x40;
    if (d[7] & 0x40) r[2] |= 0x80;
    r[4] = d[6] & 0x01 ? 0xFF : 0;  // A
    r[5] = d[6] & 0x02 ? 0xFF : 0;  // B
    r[6] = d[6] & 0x08 ? 0xFF : 0;  // X
    r[7] = d[6] & 0x10 ? 0xFF : 0;  // Y
    r[8] = d[6] & 0x80 ? 0xFF : 0;  // Black: RB
    r[9] = d[6] & 0x40 ? 0xFF : 0;  // White: LB
    r[10] = d[9];
    r[11] = d[8];
    put16(r + 12, axis8(pad, d[1], false));
    put16(r + 14, axis8(pad, d[2], true));
    put16(r + 16, axis8(pad, d[3], false));
    put16(r + 18, axis8(pad, d[4], true));
    set_report(pad, r);
}

// DualShock 4 and DualSense over USB, input report 1 (64 bytes):
//   1 LX, 2 LY, 3 RX, 4 RY (0..255, Y 0 = up)
//   then three button bytes, b (DS4: 5, DualSense: 8):
//   b+0: hat in the low nibble (0 up, clockwise, 8 none); 10 Square, 20 Cross, 40 Circle, 80 Triangle
//   b+1: 01 L1, 02 R1, 04 L2, 08 R2, 10 Share/Create, 20 Options, 40 L3, 80 R3
//   b+2: 01 PS, 02 touchpad click (DualSense: 04 mute)
//   and the analog L2, R2 (DS4: 8, 9; DualSense: 5, 6)
static void from_sony(const u8 *d, u32 length, Pad *pad, u32 b, u32 l2)
{
    if (length < b + 3 || length < l2 + 2 || d[0] != 0x01) return;
    static const u8 hat[8] = { 0x01, 0x09, 0x08, 0x0A, 0x02, 0x06, 0x04, 0x05 };
    u8 r[20] = { 0, 20 };
    u8 h = d[b] & 0x0F;
    r[2] = h < 8 ? hat[h] : 0;
    if (d[b + 1] & 0x20) r[2] |= 0x10;  // Options: Start
    if (d[b + 1] & 0x10) r[2] |= 0x20;  // Share/Create: Back
    if (d[b + 1] & 0x40) r[2] |= 0x40;
    if (d[b + 1] & 0x80) r[2] |= 0x80;
    r[4] = d[b] & 0x20 ? 0xFF : 0;  // A: Cross
    r[5] = d[b] & 0x40 ? 0xFF : 0;  // B: Circle
    r[6] = d[b] & 0x10 ? 0xFF : 0;  // X: Square
    r[7] = d[b] & 0x80 ? 0xFF : 0;  // Y: Triangle
    r[8] = d[b + 1] & 0x02 ? 0xFF : 0;  // Black: R1
    r[9] = d[b + 1] & 0x01 ? 0xFF : 0;  // White: L1
    r[10] = d[l2];
    r[11] = d[l2 + 1];
    pad->guide = d[b + 2] & 0x01;  // PS (the Hunter 360 dongle's Guide, if it sends it)
    if (b == 8 && length >= 55) {  // DualSense: the jack (status byte 54: 01 headphones, 02 microphone) and mute
        u8 audio = pad->audio & PADAUDIO_USB;
        if (d[54] & 0x01) audio |= PADAUDIO_HEADPHONES;
        if (d[54] & 0x02) audio |= PADAUDIO_HEADSET_MIC;
        if (d[b + 2] & 0x04) audio |= PADAUDIO_MUTE_BUTTON;
        pad->audio = audio;
        u32 tenths = d[53] >> 4 == 2 ? 10 : d[53] & 0x0F;  // status byte 53: 1x charging, 2x full; tenths
        pad->battery = (u8)((tenths > 10 ? 10 : tenths) * 10 + 1) | (d[53] >> 4 == 1 ? 0x80 : 0);
    }
    put16(r + 12, axis8(pad, d[1], false));
    put16(r + 14, axis8(pad, d[2], true));
    put16(r + 16, axis8(pad, d[3], false));
    put16(r + 18, axis8(pad, d[4], true));
    set_report(pad, r);
}

// DualShock 4 output report 5: rumble and the light bar.
static const u8 ds4_colours[4][3] = { { 0, 0, 64 }, { 64, 0, 0 }, { 0, 64, 0 }, { 64, 0, 64 } };  // the PS4's player colours

static u32 ds4_output(u8 *out, u8 small, u8 big, int player)
{
    for (int i = 0; i < 32; i++) out[i] = 0;
    out[0] = 0x05;
    out[1] = 0x07;  // rumble, light bar, flash
    out[4] = small;
    out[5] = big;
    for (int i = 0; i < 3; i++) out[6 + i] = ds4_colours[player & 3][i];
    return 32;
}

// DualSense output report 2 (48 bytes, as Linux's hid-playstation sends it):
//   1 flags: 01 rumble (old firmware), 02 rumble instead of the haptics
//   2 flags: 04 light bar, 10 player LEDs
//   3 right (small) motor, 4 left (big)
//   39 flags: 02 the light bar setup in 42, 04 rumble (firmware 2.24 and later)
//   42 setup: 02 lets go of its own blue light, so the light bar can be set
//   44 player LEDs, 45..47 light bar red, green, blue
enum { DS5_RUMBLE, DS5_RELEASE, DS5_PLAYER, DS5_AUDIO };

static u32 ds5_output(u8 *out, int what, u8 small, u8 big, int player)
{
    static const u8 leds[4] = { 0x04, 0x0A, 0x15, 0x1B };  // the PS5's: 1 to 4 of its five lit, centred
    for (int i = 0; i < 48; i++) out[i] = 0;
    out[0] = 0x02;
    if (what == DS5_RUMBLE) {
        out[1] = 0x03;  // which of the two rumble flags it reads depends on its firmware: send both
        out[39] = 0x04;
        out[3] = small;
        out[4] = big;
    } else if (what == DS5_RELEASE) {
        out[39] = 0x02;
        out[42] = 0x02;
    } else if (what == DS5_AUDIO) {
        /* Sound (as Linux's hid-playstation): with headphones in, the
         * output's left and right go to them and the speaker is muted;
         * without, the right channel goes to the speaker (volume 0x64, preamp
         * +6 dB). And the mute button's light. small: the headphones bit,
         * big: the light. */
        out[1] = 0x80 | 0x10;   // audio control, headphone volume (as over Bluetooth: no sound without it there)
        out[5] = 0x70;
        out[2] = 0x01;          // mute light
        out[8] = small ? 0x00 : 0x30;
        if (!small) {
            out[1] |= 0x20;     // speaker volume
            out[6] = 0x64;
            out[2] |= 0x80;     // audio control 2
            out[38] = 0x02;
        }
        out[9] = big ? 1 : 0;
    } else {
        out[2] = 0x14;
        out[44] = leds[player & 3];
        int colour = light_colour(player & 3);
        for (int i = 0; i < 3; i++) out[45 + i] = colour < 0 ? ds4_colours[player & 3][i] : (u8)(colour >> (16 - 8 * i));
    }
    return 48;
}

// GIP rumble, command 09: motors 0..100 (triggers, left big, right small).
static u32 gip_rumble(PadState *state, u8 *out, u8 big, u8 small)
{
    static const u8 p[13] = { 0x09, 0x00, 0, 0x09, 0x00, 0x0F, 0, 0, 0, 0, 0xFF, 0x00, 0x00 };
    for (int i = 0; i < 13; i++) out[i] = p[i];
    out[2] = state->gip_seq++;
    out[8] = (u8)(big * 100 / 255);
    out[9] = (u8)(small * 100 / 255);
    return 13;
}

/* Starts the headset's sound once host.c wants it (hs_on), a packet at a time:
 * idle, the formats (until it answers with the ones asked for), power on (until
 * it sends its volume, at most 3 s), our volumes. */
static u32 gip_headset_pending(PadState *state, Pad *pad, u8 *out)
{
    if (!state->hs_client || !state->hs_on) return 0;
    u32 now = KeTickCount, n = 0;
    u8 step = state->hs_step;
    if (step == 2) {
        if (now - state->hs_ms >= 500) state->hs_step = 1;
        return 0;
    }
    if (step == 1 && ++state->hs_tries > 8) {  // not a headset we can talk to
        gip_headset_gone(state, pad);
        state->hs_step = 0xFF;  // its status packets do not bring it back, an announce does
        return 0;
    }
    if (step == 4) {
        if (state->hs_volume || state->hs_tries >= 6) step = state->hs_step = 5;
        else if (now - state->hs_ms < 500) return 0;
    }
    if (step > 5) return 0;
    out[1] = (u8)(0x20 | state->hs_client);
    do out[2] = state->gip_seq++;
    while (!out[2]);
    switch (step) {
    case 0:
        out[0] = 0x05; out[3] = 0x01; out[4] = 0x01;
        n = 5;
        state->hs_in = 0x09;   // 24 kHz mono
        state->hs_out = 0x10;  // 48 kHz stereo
        state->hs_tries = 0;
        state->hs_volume = false;
        state->hs_step = 1;
        break;
    case 1:
        out[0] = 0x08; out[3] = 0x03; out[4] = 0x02; out[5] = state->hs_in; out[6] = state->hs_out;
        n = 7;
        state->hs_step = 2;
        break;
    case 3:
        state->hs_tries = 0;  // fall through
    case 4:
        out[0] = 0x05; out[3] = 0x01; out[4] = 0x00;
        n = 5;
        state->hs_tries++;
        state->hs_step = 4;
        break;
    case 5: {
        static const u8 volumes[8] = { 0x03, 0x04, 100, 50, 100, 0, 0, 0 };  // not muted; output, chat balance, microphone
        out[0] = 0x08; out[3] = 0x08;
        for (int i = 0; i < 8; i++) out[4 + i] = volumes[i];
        n = 12;
        state->hs_step = GIP_SOUND_READY;
        break;
    }
    }
    state->hs_ms = now;
    gip_record(true, out, n);
    return n;
}

static u32 gip_pending(PadState *state, Pad *pad, u8 *out)
{
    if (state->gip_ack.due) {  // as xpad
        for (int i = 0; i < 13; i++) out[i] = 0;
        out[0] = 0x01;
        out[1] = out[6] = (u8)(0x20 | state->gip_ack.client);
        out[2] = state->gip_ack.sequence;
        out[3] = 0x09;
        out[5] = state->gip_ack.command;
        out[7] = state->gip_ack.length;
        state->gip_ack.due = false;
        gip_record(true, out, 13);
        return 13;
    }
    // silent for a second after the power-on: send it again
    // (and, off since the bus went quiet at power-on, it ignores that: a USB
    // suspend and resume of its port, as a PC waking up, is tried 3 times)
    if (state->setup == GIP_SET_UP && !state->gip_heard && ++state->gip_wait >= (state->gip_wakes < 3 ? 300 : 1000)) {
        if (state->gip_wake == 0x80) state->gip_wake = 0;
        else if (!state->gip_wake && state->gip_wakes < 3) { state->gip_wakes++; state->gip_wake = 1; return 0; }
        else if (state->gip_wake) return 0;  // waiting for host_thread
        state->setup = 0;
    }
    if (state->setup == 0) {  // power on
        state->setup = 1;
        state->gip_heard = false;
        state->gip_wait = 0;
        out[0] = 0x05; out[1] = 0x20; out[2] = state->gip_seq++; out[3] = 0x01; out[4] = 0x00;
        gip_record(true, out, 5);
        return 5;
    }
    /* Then what xpad sends every pad: its light on, and that the security
     * handshake is done. With the power-on alone a Series pad gave input but
     * never announced the headset in its jack; set up by xpad it did, half a
     * second after a USB reset (2026-12-22). */
    if (state->setup == 1 || state->setup == 2) {
        static const u8 light[7] = { 0x0A, 0x20, 0, 0x03, 0x00, 0x01, 0x14 };
        static const u8 secure[6] = { 0x06, 0x20, 0, 0x02, 0x01, 0x00 };
        const u8 *p = state->setup == 1 ? light : secure;
        u32 n = state->setup == 1 ? sizeof light : sizeof secure;
        for (u32 i = 0; i < n; i++) out[i] = p[i];
        do out[2] = state->gip_seq++;
        while (!out[2]);
        state->setup++;
        gip_record(true, out, n);
        return n;
    }
    if (state->setup == 3) {  // rumble off (xpad's rumble reset)
        state->setup = GIP_SET_UP;
        return gip_rumble(state, out, 0, 0);
    }
    return state->gip_heard ? gip_headset_pending(state, pad, out) : 0;
}

/* The OG Hunter's dongle with no controller connected reports, every few
 * seconds for a moment, the left stick at 9D00 6200 (up-left) and nothing
 * pressed: a phantom "left" in menus (2026-12-23, always this value). */
static bool hunter_phantom(const u8 *r)
{
    for (int i = 2; i < 12; i++)
        if (r[i]) return false;
    return r[12] == 0x00 && r[13] == 0x9D && r[14] == 0x00 && r[15] == 0x62;
}

void pad_input(int kind, PadState *state, const u8 *data, u32 length, Pad *pad)
{
    switch (kind) {
    case PAD_XID: {
        if (length < 20 || data[1] < 20) return;
        u8 r[20];
        for (int i = 0; i < 20; i++) r[i] = data[i];
        if (state->hunter && hunter_phantom(r))
            for (int i = 12; i < 20; i++) r[i] = 0;
        set_report(pad, r);
        return;
    }
    case PAD_X360: from_360(state, data, length, pad); return;
    case PAD_HID: from_shanwan(data, length, pad); return;
    case PAD_DS4: from_sony(data, length, pad, 5, 8); return;
    case PAD_DS5: from_sony(data, length, pad, 8, 5); return;
    case PAD_GIP: from_gip(state, data, length, pad); return;
    }
}

u32 pad_output(int kind, PadState *state, const Pad *pad, u8 *out)
{
    (void)state;
    const u8 *r = pad->rumble;  // 00 06, left u16, right u16
    switch (kind) {
    case PAD_XID:
        for (int i = 0; i < 6; i++) out[i] = r[i];
        return 6;
    case PAD_X360:
        out[0] = 0x00; out[1] = 0x08; out[2] = 0x00;
        out[3] = r[3];  // left (big) motor
        out[4] = r[5];  // right (small) motor
        out[5] = out[6] = out[7] = 0;
        return 8;
    case PAD_DS4:
        return ds4_output(out, r[5], r[3], state->player);  // right (small) motor, left (big)
    case PAD_DS5:
        return ds5_output(out, DS5_RUMBLE, r[5], r[3], state->player);
    case PAD_GIP:
        return gip_rumble(state, out, r[3], r[5]);
    }
    return 0;
}

u32 pad_pending_output(int kind, PadState *state, int player, Pad *pad, bool mute_light, u8 *out)
{
    state->player = (u8)player;
    if (kind == PAD_GIP) return gip_pending(state, pad, out);
    if (kind == PAD_DS5) {
        if (!state->setup) {
            state->setup = 1;
            return ds5_output(out, DS5_RELEASE, 0, 0, player);
        }
        int colour = light_colour(player);
        if (state->setup == 1 || state->light_sent != colour) {
            state->setup = 2;
            state->light_sent = colour;
            return ds5_output(out, DS5_PLAYER, 0, 0, player);
        }
        // with a voice provider only: plain pad use leaves its sound as the pad has it
        u8 audio = (u8)((pad->audio & PADAUDIO_HEADPHONES) | (mute_light ? 0x80 : 0));
        if (!voice || audio == state->audio_sent) return 0;
        state->audio_sent = audio;
        return ds5_output(out, DS5_AUDIO, audio & PADAUDIO_HEADPHONES, mute_light, player);
    }
    if (kind == PAD_DS4 && !state->led_sent) {
        state->led_sent = true;
        return ds4_output(out, 0, 0, player);  // the light bar's player colour
    }
    if (kind != PAD_X360 || state->led_sent) return 0;
    state->led_sent = true;
    out[0] = 0x01;
    out[1] = 0x03;
    out[2] = (u8)(0x06 + player);  // ring quadrant 1..4 on
    return 3;
}
