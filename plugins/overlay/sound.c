// sound.c: silence while the title is paused.
#include "overlay.h"

/* The title's voices play on while its threads are paused: the APU mixes them
 * into a ring in RAM, a few milliseconds long, and the AC'97 controller plays
 * that ring to the DAC and to S/PDIF, each from a list of 32 entries (address
 * and length, as Intel's ICH). While paused the entries point at silence.
 * Their lengths stay and nothing is stopped, so reader and writer keep their
 * distance and the sound goes on as before afterwards. */
#define AC97 0xFEC00000u
#define ENTRIES 32
#define SILENCE_MAX 0x10000u  // bytes; no title is known to need more

typedef struct { u32 address, control; } Entry;  // control: the length in 16 bit samples, flags in the high half

static const u32 lists[] = { AC97 + 0x110, AC97 + 0x170 };  // PCM out, S/PDIF: each list's physical address
#define LISTS (sizeof lists / sizeof *lists)

static u8 *silence;  // kept once made: the controller may still be reading it after sound_on
static u32 silence_size;
static struct { volatile Entry *list; u32 address[ENTRIES]; } saved[LISTS];

static volatile Entry *entries(u32 which)
{
    u32 physical = *(volatile u32 *)lists[which] & ~7u;
    if (!physical) return NULL;
    u8 *list = (u8 *)(0x80000000u | physical);
    if (!MmIsAddressValid(list) || !MmIsAddressValid(list + ENTRIES * sizeof(Entry) - 1)) return NULL;
    return (volatile Entry *)list;
}

void sound_off(void)
{
    static bool told;
    u32 need = 0;
    for (u32 l = 0; l < LISTS; l++) {
        saved[l].list = entries(l);
        for (u32 i = 0; saved[l].list && i < ENTRIES; i++) {
            u32 bytes = (saved[l].list[i].control & 0xFFFF) * 2;
            if (saved[l].list[i].address && bytes > need) need = bytes;
        }
        if (!told) {
            volatile Entry *e = saved[l].list;
            note("sound: list %u at %x, entries %x/%x %x/%x", l, (u32)e, e ? e[0].address : 0, e ? e[0].control : 0,
                 e ? e[1].address : 0, e ? e[1].control : 0);
        }
    }
    told = true;
    if (need && need <= SILENCE_MAX && need > silence_size) {
        u8 *bigger = MmAllocateContiguousMemory(need);
        if (bigger) {
            for (u32 i = 0; i < need; i++) bigger[i] = 0;
            if (silence) MmFreeContiguousMemory(silence);  // not played now: sound_on was long ago
            silence = bigger;
            silence_size = need;
        }
    }
    if (!need || need > silence_size) {
        if (need) note("sound: no silence of %u bytes, it plays on", need);
        for (u32 l = 0; l < LISTS; l++) saved[l].list = NULL;
        return;
    }
    __asm__ volatile("wbinvd");
    u32 quiet = (u32)MmGetPhysicalAddress(silence);
    for (u32 l = 0; l < LISTS; l++)
        for (u32 i = 0; saved[l].list && i < ENTRIES; i++) {
            saved[l].address[i] = saved[l].list[i].address;
            if (saved[l].address[i]) saved[l].list[i].address = quiet;
        }
}

void sound_on(void)
{
    u32 quiet = silence ? (u32)MmGetPhysicalAddress(silence) : 0;
    for (u32 l = 0; l < LISTS; l++) {
        // an entry that is not ours any more was set by the title's interrupt
        for (u32 i = 0; saved[l].list && i < ENTRIES; i++)
            if (saved[l].address[i] && saved[l].list[i].address == quiet) saved[l].list[i].address = saved[l].address[i];
        saved[l].list = NULL;
    }
}
