/* Bluetooth pads from a Pico W Modxo (modxo/: the btpad module and its
 * mailbox, btpad_mailbox.h). Modxo runs the radio and turns each pad into the
 * original gamepad's report; this side polls the mailbox over LPC from the
 * 1 ms timer and hands the reports to the title like any other pad.
 *
 * Players: a wired pad always has the port it is plugged into. Bluetooth pad
 * n (Modxo's slot, the order pads connected in) takes front port n, or the
 * next one free if something is plugged in there; at a title's start only
 * once the wired pads were looked for. With no port free it waits.
 *
 * Without a Modxo, or with one without btpad, nothing here runs. */
#include "usbpad.h"
#include "../ini.h"
#include "../../modxo/btpad_mailbox.h"

#define MODXO_CHIP_ID 0xDEAD   // Modxo's own: reads 0xAF
#define ROOT(front) (((front) + 2) & 3)  // the inverse of host.c's FRONT

static bool on;
static bool owned[PLAYERS];          // by root port: the Bluetooth pad's
static signed char port_of[BTPAD_PADS] = { -1, -1, -1, -1 };  // a slot's root port, -1 none
static u32 rumble_sent[PLAYERS];
static int light_sent[BTPAD_PADS];   // by slot: light_colour() as Modxo was last told; LIGHT_UNKNOWN: not yet
#define LIGHT_UNKNOWN (-2)
static volatile u8 blocked;          // slots waiting for a port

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

bool btpad_owns(int player)
{
    return owned[player];
}

/* Modxo takes DualSense and Xbox (LE) pads. AUDIO_PAD is voicepad's too: its
 * thread has the top priority, so it cannot be cut in on from here, and with
 * DPCs held off it does not cut in either. */
static u8 audio_state(int player)
{
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    outb(BTPAD_AUDIO_PAD, pads[player].bt_slot);
    u8 state = inb(BTPAD_AUDIO_STATE);
    KfLowerIrql(irql);
    return state;
}

const char *btpad_type(int player)
{
    u8 state = audio_state(player);
    if (state == 0xFF) return "Bluetooth pad";  // a Modxo without sound cannot tell
    return state & BTPAD_AUDIO_DUALSENSE ? "DualSense (BT)" : "XO/XS (BT)";
}

bool btpad_pad_light(int player)
{
    u8 state = audio_state(player);
    return state != 0xFF && state & BTPAD_AUDIO_DUALSENSE && inb(BTPAD_LIGHT_PAD) == 1;
}

int btpad_pairing(void)
{
    if (!on || inb(BTPAD_VERSION) != BTPAD_API_VERSION) return -1;
    u8 state = inb(BTPAD_STATE);
    if (!(state & BTPAD_STATE_RADIO)) return -1;
    return state & BTPAD_STATE_PAIRING ? 1 : 0;
}

void btpad_pair(bool open)
{
    if (btpad_pairing() < 0) return;
    outb(BTPAD_STATE, open ? BTPAD_CMD_PAIR : BTPAD_CMD_PAIR_STOP);
    note("Bluetooth pairing %s from the overlay", open ? "opened" : "closed");
}

bool btpad_connecting(void)
{
    return btpad_pairing() >= 0 && inb(BTPAD_LATCH) == 1;
}

int btpad_stored(void)
{
    return btpad_pairing() < 0 ? 0 : BTPAD_STATE_BONDS(inb(BTPAD_STATE));
}

// Connected pads go too, perhaps the only one there is to open pairing with:
// so it opens by itself. (The Pico takes the commands in order.)
void btpad_forget(void)
{
    if (btpad_pairing() < 0) return;
    outb(BTPAD_STATE, BTPAD_CMD_FORGET_ALL);
    outb(BTPAD_STATE, BTPAD_CMD_PAIR);
    note("Bluetooth pads all forgotten from the overlay, pairing opened");
}

// Only the pad on this port, and pairing opens to pair it again. (A Modxo from
// before 2026-12-23 does not know the command: the pad stays.)
void btpad_forget_pad(int player)
{
    if (btpad_pairing() < 0 || !owned[player]) return;
    outb(BTPAD_STATE, BTPAD_CMD_FORGET | pads[player].bt_slot);
    outb(BTPAD_STATE, BTPAD_CMD_PAIR);
    note("front port %u: its Bluetooth pad forgotten from the overlay, pairing opened", (ULONG)((player + 2) & 3) + 1);
}

// A Bluetooth pad leaves its port (gone, or Modxo stopped answering).
static void drop(int slot)
{
    int p = port_of[slot];
    if (p < 0) return;
    port_of[slot] = -1;
    owned[p] = false;
    u32 saved = mmio_interrupts_off();
    for (int i = 2; i < 20; i++) pads[p].report[i] = 0;
    pads[p].report_serial++;
    pads[p].guide = false;
    pads[p].audio = 0;
    pads[p].battery = 0;
    mmio_interrupts_restore(saved);
    pad_detach(p);
}

// A port for a slot: its own number's, else the next; one with something
// plugged into it (perhaps a pad still starting) only if there is no other.
static int free_port(int slot)
{
    for (int plugged = 0; plugged < 2; plugged++)
        for (int i = 0; i < PLAYERS; i++) {
            int p = ROOT((slot + i) & 3);
            if (!pads[p].present && !owned[p] && (plugged || !host_plugged(p))) return p;
        }
    return -1;
}

void btpad_yield(int player)
{
    bool moved = false;
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    for (int slot = 0; slot < BTPAD_PADS; slot++) {
        if (port_of[slot] != player) continue;
        for (int p = 0; p < PLAYERS; p++) moved |= !pads[p].present && !owned[p] && !host_plugged(p);
        if (moved) drop(slot), blocked |= 1 << slot;  // the next poll finds it another
    }
    KfLowerIrql(irql);
    if (!moved) return;
    note("front port %u: a wired pad came, the Bluetooth pad moves", (ULONG)((player + 2) & 3) + 1);
    LARGE_INTEGER interval = { .QuadPart = -200 * 10000 };  // the title sees the port empty first
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

// One pad's snapshot into its port. DISPATCH_LEVEL.
static void take(int slot)
{
    int p = port_of[slot];
    u8 s[BTPAD_SNAPSHOT];
    outb(BTPAD_LATCH, (u8)slot);
    for (int i = 0; i < BTPAD_SNAPSHOT; i++) s[i] = inb(BTPAD_DATA);
    if (s[0] & 0x08) return;  // bit 3 is never set: a torn read (Modxo restarting)
    bool present = s[0] & BTPAD_FLAG_PRESENT;

    if (present && p < 0) {
        if (!host_settled() || (p = free_port(slot)) < 0) {
            blocked |= 1 << slot;
            return;
        }
        owned[p] = true;
        port_of[slot] = (signed char)p;
        pads[p].bt_slot = (u8)slot;
        // It is told to be still: the pad stays connected through a reboot and keeps
        // the rumble a title left on.
        rumble_sent[p] = pads[p].rumble_serial - 1;
        light_sent[slot] = LIGHT_UNKNOWN;
        pad_attach(p);
    }
    blocked &= ~(1 << slot);
    if (p < 0) return;
    if (!present) {
        drop(slot);
        return;
    }
    u8 r[20] = { 0x00, 0x14 };
    for (int i = 1; i < BTPAD_SNAPSHOT; i++) r[i + 1] = s[i];
    sticks_shape(p, r);
    u32 saved = mmio_interrupts_off();
    bool same = true;
    for (int i = 0; i < 20; i++) same &= pads[p].report[i] == r[i];
    if (!same) {
        for (int i = 0; i < 20; i++) pads[p].report[i] = r[i];
        pads[p].report_serial++;
    }
    pads[p].guide = s[0] & BTPAD_FLAG_GUIDE;
    pads[p].audio = PADAUDIO_BLUETOOTH;  // its sound, if any, is voicepad and Modxo's
    u8 tenths = BTPAD_BATTERY(s[0]);
    pads[p].battery = s[0] & BTPAD_FLAG_BATTERY ? (tenths > 10 ? 10 : tenths) * 10 + 1 : 0;
    mmio_interrupts_restore(saved);
}

// USBPAD_RUMBLE (percent, 100-400): the game's motor strength times this, capped at full.
static ULONG rumble_gain = 100;

static u8 strength(u8 value)
{
    ULONG v = (ULONG)value * rumble_gain / 100;
    return v > 255 ? 255 : (u8)v;
}

static void send_light(int slot, int colour)
{
    light_sent[slot] = colour;
    outb(BTPAD_LIGHT_PAD, (u8)(colour < 0 ? slot | BTPAD_LIGHT_OWN : slot));
    if (colour < 0) return;
    outb(BTPAD_LIGHT, (u8)(colour >> 16));
    outb(BTPAD_LIGHT, (u8)(colour >> 8));
    outb(BTPAD_LIGHT, (u8)colour);
}

void btpad_poll(void)
{
    if (!on) return;
    u8 changed = inb(BTPAD_CHANGED);
    /* 0xFF is also what an unanswered read gives: Modxo gone (the Pico
     * resetting). Its pads leave their ports; when it answers again every
     * slot is read afresh. */
    static bool lost;
    if (changed == 0xFF && inb(BTPAD_VERSION) != BTPAD_API_VERSION) {
        if (!lost) {
            lost = true;
            for (int slot = 0; slot < BTPAD_PADS; slot++)
                drop(slot);
        }
        return;
    }
    if (lost) {
        lost = false;
        changed = (1 << BTPAD_PADS) - 1;
    }
    u8 stuck = blocked;
    for (int slot = 0; slot < BTPAD_PADS; slot++) {
        // a pad waiting for a port is looked at again every time
        if (changed & (1 << slot) || (stuck & (1 << slot) && changed & (0x10 << slot))) take(slot);
        int p = port_of[slot];
        if (p >= 0 && pads[p].rumble_serial != rumble_sent[p]) {
            rumble_sent[p] = pads[p].rumble_serial;
            outb(BTPAD_RUMBLE_PAD, (u8)slot);
            outb(BTPAD_RUMBLE_LEFT, strength(pads[p].rumble[3]));
            outb(BTPAD_RUMBLE_RIGHT, strength(pads[p].rumble[5]));
        }
        int colour = p < 0 ? 0 : light_colour((p + 2) & 3);
        if (p >= 0 && colour != light_sent[slot]) send_light(slot, colour);
    }
}

/* Settings in plugins.ini (ini.h):
 *   USBPAD_BTFAKE = True   Modxo plays a scripted pad 0 (test without a radio)
 *   USBPAD_BTIDLE = 10     minutes untouched before a pad is turned off, 0-63, 0 never
 *   USBPAD_RUMBLE = 100    rumble strength in percent, 100-400 (capped at the pad's full) */
#define BTIDLE_DEFAULT 10

static void send_settings(void)
{
    char *ini = ini_load();
    bool fake = ini_bool(ini, "USBPAD_BTFAKE", false);
    ULONG idle = BTIDLE_DEFAULT, gain = 0;
    ini_number(ini_value(ini, "USBPAD_BTIDLE"), &idle);
    if (idle > 63) idle = 63;
    if (ini_number(ini_value(ini, "USBPAD_RUMBLE"), &gain) && gain) {
        rumble_gain = gain < 100 ? 100 : gain > 400 ? 400 : gain;
        note("USBPAD_RUMBLE: Bluetooth pads rumble at %u percent", rumble_gain);
    }
    ini_free(ini);
    outb(BTPAD_STATE, fake ? BTPAD_CMD_FAKE_ON : BTPAD_CMD_FAKE_OFF);
    outb(BTPAD_STATE, (u8)(BTPAD_CMD_IDLE | idle));
    if (fake) note("USBPAD_BTFAKE: Modxo plays a test pad as Bluetooth player 1");
    if (idle != BTIDLE_DEFAULT) note("USBPAD_BTIDLE: pads turn off after %u min untouched (0: never)", idle);
}

bool btpad_start(void)
{
    u8 id = inb(MODXO_CHIP_ID);
    if (id != 0xAF) return false;
    u8 version = inb(BTPAD_VERSION);
    if (version != BTPAD_API_VERSION) {
        note("Modxo without Bluetooth pads (btpad version %x)", (ULONG)version);
        return false;
    }
    u8 state = inb(BTPAD_STATE);
    note("Modxo Bluetooth pads: radio %s, %u stored%s", state & BTPAD_STATE_FAILED ? "failed" : state & BTPAD_STATE_RADIO ? "up" : "starting",
         (ULONG)BTPAD_STATE_BONDS(state), state & BTPAD_STATE_PAIRING ? ", pairing" : "");
    send_settings();
    // Pads that connected before this boot: their snapshots have not changed.
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    for (int slot = 0; slot < BTPAD_PADS; slot++) take(slot);
    on = true;
    KfLowerIrql(irql);
    return true;
}

/* Modxo's log lines into usbpad.log, and anything worth a line here; from
 * host_thread (passive level), every 50 ms. */
void btpad_note(void)
{
    if (!on) return;
    static char line[100];
    static ULONG used;
    for (int n = 0; n < 512; n++) {
        u8 c = inb(BTPAD_LOG);
        if (!c || c == 0xFF) break;  // 0xFF: Modxo not answering (log text is ASCII)
        if (c == '\n' || used == sizeof line - 1) {
            line[used] = 0;
            note("modxo: %s", line);
            used = 0;
            if (c == '\n') continue;
        }
        line[used++] = (char)c;
    }
    static u8 told;
    static signed char told_port[BTPAD_PADS] = { -1, -1, -1, -1 };
    for (int slot = 0; slot < BTPAD_PADS; slot++) {
        signed char p = port_of[slot];
        if (p != told_port[slot] && p >= 0) note("Bluetooth pad %u: front port %u", (ULONG)slot + 1, (ULONG)((p + 2) & 3) + 1);
        told_port[slot] = p;
    }
    u8 b = host_settled() ? blocked : 0;
    if (b & ~told)
        for (int slot = 0; slot < BTPAD_PADS; slot++)
            if (b & ~told & (1 << slot)) note("Bluetooth pad %u: no port free", (ULONG)slot + 1);
    told = b;
}
