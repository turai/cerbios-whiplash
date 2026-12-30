/* voicepad: see voicepad.h. Settings in plugins.ini (ini.h):
 *   VOICEPAD = True          on; anything else: voicepad does nothing and unloads
 *   VOICEPAD_PADMIC = True   a Communicator also with nothing in the pad's jack: the
 *                            pad's own microphone and speaker (default: a headset only)
 *   VOICEPAD_MICGAIN = 100   microphone level, percent (25-800); ...GAIN1 to 4: one front port's
 *   VOICEPAD_VOLUME = 100    output level, percent (0-400); ...VOLUME1 to 4: one front port's
 *   VOICEPAD_TEST = tone     every pad gets a Communicator whose microphone is a
 *                            440 Hz tone (the title's side, no pad sound needed)
 *   VOICEPAD_TEST = echo     each pad plays its own microphone back (the pad's
 *                            side, no game needed)
 *
 * The sound of each player goes through two rings of 16-bit samples at the
 * title's rate (8000-24000 Hz): mic (pad to title) and out (title to pad).
 * USB pads fill and drain them from usbpad's DPC (pad_mic, pad_speaker);
 * Bluetooth pads from voicepad's thread, which codes their Opus frames.
 * Each ring has one writer and one reader, so no locks: on one CPU a word
 * store is whole. */
#include "voicepad.h"
#include "../plugin.h"
#include "../ini.h"
#include "../usbpad/api.h"
#include "../../modxo/btpad_mailbox.h"

#define PLAYERS USBPAD_PLAYERS
#define RING 2048            // samples: 85 ms at 24 kHz
#define ECHO_RATE 16000
#define BT_RATE 45000        // what one 480-sample output frame per 10.67 ms plays at (see bt_speaker)

enum { TEST_NONE, TEST_TONE, TEST_ECHO };
enum { SRC_NONE, SRC_USB, SRC_BT };

static int test;
static bool padmic;
static u32 mic_gain[PLAYERS], volume[PLAYERS];  // by player

// --- rings ------------------------------------------------------------------

typedef struct {
    s16 s[RING];
    volatile u32 head, tail;
    bool primed;  // the reader's: it has let enough in to start
} Ring;

#define barrier() __asm__ volatile("" ::: "memory")

static u32 ring_count(const Ring *r) { return r->head - r->tail; }

static void ring_put(Ring *r, s16 x)
{
    u32 h = r->head;
    if (h - r->tail >= RING) return;  // full: the reader is far behind and drops some itself
    r->s[h & (RING - 1)] = x;
    barrier();
    r->head = h + 1;
}

static bool ring_get(Ring *r, s16 *x)
{
    u32 t = r->tail;
    if (r->head == t) {
        r->primed = false;
        return false;
    }
    *x = r->s[t & (RING - 1)];
    barrier();
    r->tail = t + 1;
    return true;
}

/* The reader, before a read: false means play silence for now. It starts
 * once 20 ms are in, and skips back to 20 ms when more than 75 ms wait. */
static bool ring_ready(Ring *r, u32 rate, u32 prime)
{
    u32 count = ring_count(r), most = rate * 3 / 40;
    if (count > most + prime) {
        r->tail = r->head - prime;
        count = prime;
    }
    if (!r->primed && count < prime) return false;
    r->primed = count > 0;
    return r->primed;
}

// --- resampling ---------------------------------------------------------------

/* Down: averages the input samples of each output sample's period (a box
 * filter, enough for voice). Up: linear between input samples. Steps are
 * 16.16 fixed point; rates stay below 65536. */
typedef struct { u32 step, phase; int sum, n; u32 from, to; } Down;
typedef struct { u32 step, phase; int prev, cur; u32 from, to; } Up;

static void down_rates(Down *d, u32 from, u32 to)
{
    if (d->from == from && d->to == to) return;
    *d = (Down){ .step = (to << 16) / from, .from = from, .to = to };
}

static bool down_push(Down *d, int x, s16 *out)
{
    d->sum += x;
    d->n++;
    d->phase += d->step;
    if (d->phase < 0x10000) return false;
    d->phase -= 0x10000;
    *out = (s16)(d->sum / d->n);
    d->sum = d->n = 0;
    return true;
}

static void up_rates(Up *u, u32 from, u32 to)
{
    if (u->from == from && u->to == to) return;
    *u = (Up){ .step = (from << 16) / to, .from = from, .to = to };
}

static s16 up_value(const Up *u) { return (s16)(u->prev + (((u->cur - u->prev) * (int)(u->phase >> 1)) >> 15)); }

/* The next sample at the output rate. Below the ring's rate (a 360 pad's 8 kHz)
 * it is the average of the samples it stands for. */
static bool up_next(Up *u, Ring *r, int *out)
{
    int sum = 0, n = 0;
    u->phase += u->step;
    while (u->phase >= 0x10000) {
        s16 x;
        if (!ring_get(r, &x)) {
            u->phase -= u->step;
            return false;
        }
        u->phase -= 0x10000;
        u->prev = u->cur;
        u->cur = x;
        sum += x;
        n++;
    }
    *out = u->step > 0x10000 && n ? sum / n : up_value(u);
    return true;
}

static s16 level(int x, u32 percent)
{
    x = x * (int)percent / 100;
    return (s16)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
}

static void peak(volatile u32 *at, int x)
{
    u32 a = (u32)(x < 0 ? -x : x);
    if (a > *at) *at = a;
}

// --- players ------------------------------------------------------------------

typedef struct {
    // the thread's decisions
    volatile bool comm;    // a Communicator is in
    volatile bool muted;   // the pad's mute button
    volatile u8 source;    // SRC_*
    // the title's (usbpad's DPC)
    volatile u32 rate;
    Ring mic, out;
    // usbpad's DPC (USB pads, the tone)
    Down usb_down;
    Up usb_up, usb_mic_up;
    u32 tone;
    // the thread (Bluetooth pads)
    Down bt_down;
    Up bt_up;
    void *decoder, *encoder;
    bool button;
    // counted for the log
    volatile u32 mic_in, mic_out, out_in, out_out, frames_in, frames_out;
    volatile u32 mic_peak, out_peak;  // the loudest sample of the log window, from the pad and to it
} Player;

static Player players[PLAYERS];

static u32 title_rate(const Player *p) { return test == TEST_ECHO ? ECHO_RATE : p->rate ? p->rate : 16000; }
static Ring *mic_ring(Player *p) { return test == TEST_ECHO ? &p->out : &p->mic; }

// --- usbpad's calls (its 1 ms timer DPC, interrupts off) ------------------------

static void v_rate(int player, unsigned long hz)
{
    if (player >= 0 && player < PLAYERS && hz >= 8000 && hz <= 48000) players[player].rate = hz;
}

static void v_speaker(int player, const short *samples, unsigned long count)
{
    Player *p = &players[player];
    if (!p->comm || test == TEST_ECHO) return;
    for (u32 i = 0; i < count; i++) ring_put(&p->out, samples[i]);
    p->out_in += count;
}

// a sine, a quarter of it in 17 steps (64 a turn), 8000 at the top
static const s16 quarter[17] = { 0, 785, 1561, 2322, 3061, 3772, 4445, 5075, 5657, 6186, 6652, 7055, 7391, 7656, 7846, 7961, 8000 };

static s16 sine(u32 i)  // i: 0-63
{
    u32 q = i & 15;
    s16 v = i & 16 ? quarter[16 - q] : quarter[q];
    return i & 32 ? -v : v;
}

static unsigned long v_mic(int player, short *samples, unsigned long count)
{
    Player *p = &players[player];
    u32 rate = title_rate(p);
    if (test == TEST_TONE) {
        u32 step = 440u * 64 * 65536 / rate;
        for (u32 i = 0; i < count; i++, p->tone += step) samples[i] = sine(p->tone >> 16 & 63);
        p->mic_out += count;
        return count;
    }
    if (!p->comm || !ring_ready(&p->mic, rate, rate / 50)) return 0;
    u32 n = 0;
    for (s16 x; n < count && ring_get(&p->mic, &x); n++) samples[n] = p->muted ? 0 : x;
    p->mic_out += n;
    return n;
}

static void v_pad_mic(int player, const short *frames, unsigned long count, unsigned long channels, unsigned long hz)
{
    Player *p = &players[player];
    if (!p->comm || p->source != SRC_USB || test == TEST_TONE) return;
    u32 rate = title_rate(p);
    bool slower = hz < rate;  // a 360 pad's 16 kHz to a title's 22 or 24
    if (slower) up_rates(&p->usb_mic_up, hz, rate);
    else down_rates(&p->usb_down, hz, rate);
    Ring *r = mic_ring(p);
    for (u32 i = 0; i < count; i++, frames += channels) {
        int x = channels >= 2 ? (frames[0] + frames[1]) / 2 : frames[0];
        peak(&p->mic_peak, x);
        s16 y;
        if (slower) {
            Up *u = &p->usb_mic_up;
            u->prev = u->cur;
            u->cur = level(x, mic_gain[player]);
            for (; u->phase < 0x10000; u->phase += u->step)
                if (!p->muted) ring_put(r, up_value(u)), p->mic_in++;
            u->phase -= 0x10000;
        } else if (down_push(&p->usb_down, level(x, mic_gain[player]), &y) && !p->muted) ring_put(r, y), p->mic_in++;
    }
}

static bool v_pad_speaker(int player, short *frames, unsigned long count, unsigned long channels, unsigned long hz)
{
    Player *p = &players[player];
    if (!p->comm || p->source != SRC_USB) return false;
    u32 rate = title_rate(p);
    up_rates(&p->usb_up, rate, hz);
    if (!ring_ready(&p->out, rate, rate / 50)) return false;
    for (u32 i = 0; i < count; i++, frames += channels) {
        int y;
        if (!up_next(&p->usb_up, &p->out, &y)) break;
        frames[0] = level(y, volume[player]);
        peak(&p->out_peak, frames[0]);
        if (channels >= 2) frames[1] = frames[0];
        p->out_out++;
    }
    return true;
}

// usbpad's CONTROLLERS tab (api.h USBPAD_LEVEL): steps of 10 percent, on whole tens.
static int voice_level(int player, int which, int steps)
{
    volatile u32 *at = which ? &mic_gain[player] : &volume[player];
    int low = which ? 25 : 0, high = which ? 800 : 400, value = (int)*at;
    if (steps > 0) value = (value / 10 + steps) * 10;
    if (steps < 0) value = ((value + 9) / 10 + steps) * 10;
    value = value < low ? low : value > high ? high : value;
    if (steps) *at = (u32)value;
    return value;
}

static const USBPAD_VOICE provider = { v_rate, v_speaker, v_mic, v_pad_mic, v_pad_speaker };

// --- Modxo (Bluetooth pads) ---------------------------------------------------

#define MODXO_CHIP_ID 0xDEAD
static bool modxo;  // a Modxo with btpad: its pads may have sound

static inline u8 inb(u16 port)
{
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(u16 port, u8 v)
{
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static const USBPAD *usb;
static int slot_of(int player) { return (player + 2) & 3; }  // a player's front port, 0-3

// The pad's BTPAD_AUDIO_* state; 0xFF: this Modxo has no sound.
static u8 bt_state(int player)
{
    outb(BTPAD_AUDIO_PAD, usb->pads[player].bt_slot);
    return inb(BTPAD_AUDIO_STATE);
}

static void bt_command(int player, u8 command)
{
    outb(BTPAD_AUDIO_PAD, usb->pads[player].bt_slot);
    outb(BTPAD_AUDIO_STATE, command);
}

// Microphone frames waiting at Modxo: decoded into the player's ring.
static void bt_mic(int player, Player *p, u8 state)
{
    static s16 pcm[960];
    u8 frame[BTPAD_MIC_FRAME_MAX];
    for (int n = 0; n < 8 && state & BTPAD_AUDIO_MIC_WAITING; n++) {
        outb(BTPAD_AUDIO_PAD, usb->pads[player].bt_slot);
        u32 length = inb(BTPAD_AUDIO_MIC);
        if (!length || length > sizeof frame) break;
        for (u32 i = 0; i < length; i++) frame[i] = inb(BTPAD_AUDIO_MIC);
        p->frames_in++;
        state = inb(BTPAD_AUDIO_STATE);
        if (test == TEST_TONE || !p->decoder) continue;
        u32 samples = mic_decode(p->decoder, frame, length, pcm);
        down_rates(&p->bt_down, 48000, title_rate(p));
        Ring *r = mic_ring(p);
        for (u32 i = 0; i < samples; i++) {
            s16 y;
            peak(&p->mic_peak, pcm[i]);
            if (down_push(&p->bt_down, level(pcm[i], mic_gain[player]), &y) && !p->muted) ring_put(r, y), p->mic_in++;
        }
    }
}

/* Output frames for Modxo while it has room and the ring has a frame's worth.
 * DS5Dongle (awalol) found the DualSense plays a frame of 480 samples every
 * 512 samples' time at 48 kHz (10.67 ms): it resamples 512 to 480 against
 * crackling. So a frame here is 480 samples at 45 kHz of the title's sound. */
static void bt_speaker(int player, Player *p, u8 state)
{
    static s16 stereo[480 * 2];
    static u8 packet[BTPAD_SPEAKER_FRAME];
    u32 rate = title_rate(p);
    up_rates(&p->bt_up, rate, BT_RATE);
    for (u32 free = BTPAD_AUDIO_SPEAKER_FREE(state); free && p->encoder; free--) {
        u32 frame = 480 * rate / BT_RATE + 2;
        if (!ring_ready(&p->out, rate, rate * 3 / 100) || ring_count(&p->out) < frame) return;
        for (u32 i = 0; i < 480; i++) {
            int y = 0;
            up_next(&p->bt_up, &p->out, &y);
            stereo[2 * i] = stereo[2 * i + 1] = level(y, volume[player]);
            peak(&p->out_peak, stereo[2 * i]);
        }
        p->out_out += frame;
        if (!speaker_encode(p->encoder, stereo, packet)) return;
        outb(BTPAD_AUDIO_PAD, usb->pads[player].bt_slot);
        for (u32 i = 0; i < sizeof packet; i++) outb(BTPAD_AUDIO_SPEAKER, packet[i]);
        p->frames_out++;
    }
}

// --- the thread -------------------------------------------------------------------


static void sleep_ms(u32 ms)
{
    LARGE_INTEGER t = { .QuadPart = -(LONGLONG)ms * 10000 };
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static const char *source_name(int source) { return source == SRC_USB ? "USB" : source == SRC_BT ? "Bluetooth" : "no"; }

// Plugs or pulls player's Communicator; with a Bluetooth pad also its microphone and codec.
static void set_communicator(int player, Player *p, bool on, int source)
{
    if (!on) {
        usb->communicator(player, false);
        p->comm = false;
        if (p->source == SRC_BT) bt_command(player, BTPAD_AUDIO_CMD_MIC_OFF);
        p->source = SRC_NONE;
        note("player %u: Communicator out", (ULONG)slot_of(player) + 1);
        return;
    }
    if (source == SRC_BT) {
        if (!p->decoder) p->decoder = mic_decoder_new();
        if (!p->encoder) p->encoder = speaker_encoder_new();
        if (!p->decoder || !p->encoder) note("player %u: no memory for the codec", (ULONG)slot_of(player) + 1);
        bt_command(player, BTPAD_AUDIO_CMD_MIC_ON);
    }
    p->mic.tail = p->mic.head;
    p->out.tail = p->out.head;
    p->mic.primed = p->out.primed = false;
    p->source = (u8)source;
    p->comm = true;
    usb->communicator(player, true);
    if (p->muted) {  // a mute kept from an earlier title (state.c): its light on again
        if (source == SRC_USB) usb->mute_light(player, true);
        else if (source == SRC_BT) bt_command(player, BTPAD_AUDIO_CMD_MUTE_LIGHT_ON);
    }
    note("player %u: Communicator in (%s pad sound)", (ULONG)slot_of(player) + 1, source_name(source));
}

// Mutes last across titles (state.c), kept by front port.
static void save_mutes(void)
{
    bool muted[4];
    for (int i = 0; i < PLAYERS; i++) muted[slot_of(i)] = players[i].muted;
    state_save(muted);
}

static void load_mutes(void)
{
    bool muted[4] = { false };
    state_load(muted);
    for (int i = 0; i < PLAYERS; i++) players[i].muted = muted[slot_of(i)];
}

static void follow(int player, Player *p)
{
    const volatile USBPAD_PAD *pad = &usb->pads[player];
    u8 audio = pad->audio;
    bool present = pad->present;
    int source = SRC_NONE;
    bool headset = false, button = false;
    u8 state = 0;
    if (present && (audio & PADAUDIO_USB)) {
        source = SRC_USB;
        headset = audio & PADAUDIO_HEADPHONES;
        button = audio & PADAUDIO_MUTE_BUTTON;
    } else if (present && (audio & PADAUDIO_BLUETOOTH) && modxo) {
        state = bt_state(player);
        if (state == 0xFF) {
            modxo = false;
            note("Modxo has no sound for Bluetooth pads (an older btpad)");
        } else if (state & BTPAD_AUDIO_DUALSENSE) {
            source = SRC_BT;
            headset = state & BTPAD_AUDIO_HEADPHONES;
            button = state & BTPAD_AUDIO_MUTE_BUTTON;
        }
    }
    bool want = present && (test == TEST_TONE || (source != SRC_NONE && (headset || padmic || test == TEST_ECHO)));
    if (p->comm && (!want || source != p->source)) set_communicator(player, p, false, SRC_NONE);
    if (want && !p->comm) set_communicator(player, p, true, source);
    if (!p->comm) {
        p->button = false;
        return;
    }
    // the mute button turns the microphone off and on, its light shows it off
    if (button && !p->button) {
        p->muted = !p->muted;
        if (source == SRC_USB) usb->mute_light(player, p->muted);
        else if (source == SRC_BT) bt_command(player, p->muted ? BTPAD_AUDIO_CMD_MUTE_LIGHT_ON : BTPAD_AUDIO_CMD_MUTE_LIGHT_OFF);
        note("player %u: microphone %s", (ULONG)slot_of(player) + 1, p->muted ? "muted" : "on");
        save_mutes();
    }
    p->button = button;
    if (source == SRC_BT) {
        bt_mic(player, p, state);
        bt_speaker(player, p, bt_state(player));
    }
}

static bool log_counts;  // VOICEPAD_LOG
static void note_counts(void)
{
    for (int i = 0; i < PLAYERS; i++) {
        Player *p = &players[i];
        if (!p->comm) continue;
        note("player %u: %u Hz; mic %u in, %u to title; out %u from title, %u played; frames %u in, %u out; peak %u in, %u out",
             (ULONG)slot_of(i) + 1, title_rate(p), p->mic_in, p->mic_out, p->out_in, p->out_out, p->frames_in, p->frames_out, p->mic_peak, p->out_peak);
        p->mic_peak = p->out_peak = 0;
    }
}

static VOID NTAPI voice_thread(PVOID context)
{
    (void)context;
    KeSetPriorityThread(KeGetCurrentThread(), 15);  // the top normal priority: Bluetooth frames come every 10 ms
    for (int tries = 0; !(usb = usbpad_find()); tries++) {
        if (tries == 20) note("waiting for usbpad (version %u or later)", (ULONG)USBPAD_VERSION);
        sleep_ms(250);
    }
    modxo = inb(MODXO_CHIP_ID) == 0xAF && inb(BTPAD_VERSION) == BTPAD_API_VERSION;
    load_mutes();
    usb->voice(&provider);
    usb->voice_level(voice_level);
    note("on: USB pads%s; %s", modxo ? " and Modxo Bluetooth pads" : "",
         test == TEST_TONE ? "test: tone" : test == TEST_ECHO ? "test: echo" : padmic ? "pad microphones too" : "headsets only");
    u32 logged_ms = (u32)(KeQueryInterruptTime() / 10000);
    for (;;) {
        for (int i = 0; i < PLAYERS; i++) follow(i, &players[i]);
        u32 now_ms = (u32)(KeQueryInterruptTime() / 10000);  // (a 5 ms sleep takes about 7)
        if (log_counts && now_ms - logged_ms >= 10000) logged_ms = now_ms, note_counts();
        sleep_ms(5);
    }
}

// The kernel runs a new thread through this; it has none of its own (NULL jumps to 0).
static VOID NTAPI thread_start(PKSTART_ROUTINE start, PVOID context)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) KfLowerIrql(PASSIVE_LEVEL);
    start(context);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static u32 percent(const char *ini, const char *key, int front, u32 fallback, u32 low, u32 high)
{
    ULONG n;
    if (!ini_number(ini_port_value(ini, key, front), &n)) return fallback;
    return n < low ? low : n > high ? high : n;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    char *ini = ini_load();
    bool on = ini_bool(ini, "VOICEPAD", false);
    padmic = ini_bool(ini, "VOICEPAD_PADMIC", false);
    log_counts = ini_bool(ini, "VOICEPAD_LOG", false);
    static const char *const tests[] = { "tone", "echo" };
    ULONG chosen;
    if (ini_choice(ini_value(ini, "VOICEPAD_TEST"), tests, 2, &chosen)) test = chosen ? TEST_ECHO : TEST_TONE;
    for (int i = 0; i < PLAYERS; i++) {
        mic_gain[i] = percent(ini, "VOICEPAD_MICGAIN", slot_of(i), 100, 25, 800);
        volume[i] = percent(ini, "VOICEPAD_VOLUME", slot_of(i), 100, 0, 400);
    }
    ini_free(ini);
    if (!on) {
        note("VOICEPAD is not True in plugins.ini: off");
        return STATUS_UNSUCCESSFUL;
    }
    for (int i = 0; i < PLAYERS; i++) players[i].rate = 16000;
    HANDLE thread;
    // CELT keeps its scratch in variable-length arrays: a stack of 64 KB, not the usual 12
    if (!NT_SUCCESS(PsCreateSystemThreadEx(&thread, 0, 64 * 1024, 0, NULL, voice_thread, NULL, FALSE, FALSE, thread_start))) {
        note("no thread");
        return STATUS_UNSUCCESSFUL;
    }
    NtClose(thread);
    note("at %x", (ULONG)info->base);
    return STATUS_SUCCESS;
}
