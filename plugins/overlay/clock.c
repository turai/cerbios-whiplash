// clock.c: a title that keeps time by the processor's cycle counter does not see
// the time it was paused.
//
// XAPI's QueryPerformanceCounter is the bare rdtsc, linked into the title, the
// same 17 bytes in every XDK seen. OutRun 2006 plays as many 1/60 s steps a frame
// as have gone by on it: after 8 s in the menu the race timer fell by 8 and the
// car drove on alone. The counter itself cannot be set back (a write clears its
// upper half on this processor), so the function goes to one here that takes the
// paused time off. Written before the title's first instruction runs, so nobody
// is inside it. Code with an rdtsc of its own (profiling, D3D) keeps the real one.
#include "overlay.h"

#define XBE ((const volatile u32 *)0x10000)
#define XBE_SECTIONS (0x11C / 4)
#define XBE_SECTION_HEADERS (0x120 / 4)
#define SECTION_WORDS (0x38 / 4)  // flags, address, size, ...
#define SECTION_EXECUTABLE 4

static const u8 counter[17] = {
    0x8B, 0x4C, 0x24, 0x04,  // mov ecx, [esp + 4]
    0x0F, 0x31,              // rdtsc
    0x89, 0x01,              // mov [ecx], eax
    0x89, 0x51, 0x04,        // mov [ecx + 4], edx
    0x33, 0xC0, 0x40,        // return TRUE
    0xC2, 0x04, 0x00,
};

static unsigned long long paused_at;
static volatile u32 paused_cycles[2] __attribute__((used));  // low, high

static unsigned long long cycles(void)
{
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (unsigned long long)hi << 32 | lo;
}

/* The title's QueryPerformanceCounter from now on. Interrupts off: a thread
 * paused between the counter and the paused time would mix before and after.
 * Changes what the original does: eax, ecx, edx. */
static __attribute__((naked, used)) void title_counter(void)
{
    __asm__ volatile("movl 4(%%esp), %%ecx\n\t"
                     "pushfl\n\t"
                     "cli\n\t"
                     "rdtsc\n\t"
                     "subl %c0, %%eax\n\t"
                     "sbbl %c0+4, %%edx\n\t"
                     "popfl\n\t"
                     "movl %%eax, (%%ecx)\n\t"
                     "movl %%edx, 4(%%ecx)\n\t"
                     "xorl %%eax, %%eax\n\t"
                     "incl %%eax\n\t"
                     "ret $4" ::"i"(paused_cycles));
}

static bool is_counter(const u8 *p)
{
    for (u32 i = 0; i < sizeof counter; i++)
        if (p[i] != counter[i]) return false;
    return true;
}

// Once, with the title loaded and not started.
void clock_hook(void)
{
    u32 t0 = KeTickCount, found = 0, at = 0;
    const volatile u32 *section = (const volatile u32 *)XBE[XBE_SECTION_HEADERS];
    for (u32 n = XBE[XBE_SECTIONS]; n; n--, section += SECTION_WORDS) {
        if (!(section[0] & SECTION_EXECUTABLE)) continue;
        u32 end = section[1] + section[2];
        for (u32 a = section[1]; a + sizeof counter <= end; a++) {
            // Not every section is in memory from the start.
            if ((a == section[1] || !(a & 0xFFF)) && !MmIsAddressValid((PVOID)a)) {
                a |= 0xFFF;
                continue;
            }
            if (*(const u8 *)a != counter[0]) continue;
            if ((a ^ (a + sizeof counter - 1)) & ~0xFFFu && !MmIsAddressValid((PVOID)(a + sizeof counter - 1))) continue;
            if (!is_counter((const u8 *)a)) continue;
            u8 jump[5] = { 0xE9 };
            *(u32 *)(jump + 1) = (u32)title_counter - (a + sizeof jump);
            write_code((u8 *)a, jump, sizeof jump);
            found++, at = a;
        }
    }
    if (found) note("the title's performance counter (%u, last at %x) goes by ours; %u ms", found, at, KeTickCount - t0);
}

// The title's threads stand still from here to clock_go_on().
void clock_pause(void) { paused_at = cycles(); }

void clock_go_on(void)
{
    unsigned long long total = ((unsigned long long)paused_cycles[1] << 32 | paused_cycles[0]) + (cycles() - paused_at);
    paused_cycles[0] = (u32)total, paused_cycles[1] = (u32)(total >> 32);
}
