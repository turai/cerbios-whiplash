// sound.c: the title's sound, as the AC'97 controller plays it to the DAC: a
// ring in RAM, a list of 32 buffers (overlay/sound.c), which the APU fills
// ahead of it. What was played since the last look is copied from behind the
// controller's place. Played data stays until the APU comes around again.
//
// The controller and the APU read and write through the caches (as the NIC
// does), so plain cached reads see it.
#include "xdi.h"

#define AC97 0xFEC00000u
#define PCM_LIST (*(volatile u32 *)(AC97 + 0x110))     // the list's physical address
#define PCM_INDEX (*(volatile u8 *)(AC97 + 0x114))     // the buffer being played
#define PCM_LEFT (*(volatile u16 *)(AC97 + 0x118))     // 16-bit samples left of it
#define PCM_CONTROL (*(volatile u8 *)(AC97 + 0x11B))
#define RUNNING 1
#define ENTRIES 32

typedef struct { u32 address, control; } Entry;  // control: length in 16-bit samples, flags in the high half
#define LENGTH(entry) ((entry).control & 0xFFFE)  // whole pairs

static struct {
    XdiSound header;
    u32 pairs[XDI_PAIRS];
} packet;
static u32 filled;              // pairs in it
static bool known;              // the place below is one
static u32 last_at;             // in samples from the ring's start
static u32 last_ms;

void sound_start(void)
{
    known = false;
    filled = 0;
    packet.header = (XdiSound){ XDI_SOUND, 0 };
}

static volatile Entry *entries(void)
{
    u32 physical = PCM_LIST & ~7u;
    if (!physical || !(PCM_CONTROL & RUNNING)) return NULL;
    u8 *list = (u8 *)(0x80000000u | physical);
    if (!MmIsAddressValid(list) || !MmIsAddressValid(list + ENTRIES * sizeof(Entry) - 1)) return NULL;
    return (volatile Entry *)list;
}

static void copy_out(Entry entry, u32 from, u32 to)
{
    if (!entry.address || from >= to) return;
    const u32 *pairs = (const u32 *)(0x80000000u | entry.address);
    if (!MmIsAddressValid((PVOID)&pairs[from / 2]) || !MmIsAddressValid((PVOID)&pairs[to / 2 - 1])) return;
    for (u32 i = from / 2; i < to / 2; i++) {
        packet.pairs[filled++] = pairs[i];
        if (filled < XDI_PAIRS) continue;
        send_packet(&packet, sizeof packet);
        packet.header.position += XDI_PAIRS;
        filled = 0;
    }
}

void sound_poll(void)
{
    volatile Entry *list = entries();
    if (!list) {
        known = false;
        return;
    }
    u32 index, left;
    do {  // both from the same buffer
        index = PCM_INDEX;
        left = PCM_LEFT;
    } while (index != PCM_INDEX);
    index &= ENTRIES - 1;

    // The buffers one after the other are the ring. All titles seen have a single one, of 4096 samples.
    u32 ring = 0, at = 0, length = LENGTH(list[index]);
    for (u32 i = 0; i < ENTRIES; i++) {
        if (i == index) at = ring + (left < length ? (length - left) & ~1u : 0);
        ring += LENGTH(list[i]);
    }
    if (!ring) return;
    if (at >= ring) at = 0;
    u32 now = now_ms(), ring_ms = ring / (2 * 48);
    static u32 told;
    if (ring != told) {
        told = ring;
        note("sound: a ring of %u ms, the first buffer %u samples at %x", ring_ms, LENGTH(list[0]), list[0].address);
    }
    // Looked too late: it may have gone around, and the place says nothing.
    if (known && now - last_ms < ring_ms) {
        u32 played = (at + ring - last_at) % ring, base = 0;
        for (u32 i = 0; played; i = (i + 1) % ENTRIES) {
            Entry entry = { list[i].address, list[i].control };
            u32 end = base + LENGTH(entry);
            if (last_at >= base && last_at < end) {
                u32 count = end - last_at < played ? end - last_at : played;
                copy_out(entry, last_at - base, last_at - base + count);
                played -= count;
                last_at += count;
            }
            base = end;
            if (i == ENTRIES - 1) {
                base = 0;
                if (last_at >= end) last_at = 0;
                else break;  // the list changed meanwhile
            }
        }
    }
    known = true;
    last_at = at, last_ms = now;
}
