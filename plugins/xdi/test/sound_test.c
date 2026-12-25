/* Test of sound.c on a PC (64-bit Linux): a made-up AC'97 controller at its real
 * address plays a ring at 48 kHz, looked at in uneven steps. No pair may be missing or come twice.
 * Build and run: gcc -g -Wall -Ifake -Wno-int-to-pointer-cast -o sound_test sound_test.c ../sound.c && ./sound_test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "../xdi.h"

static u32 clock_ms, received, expected, losses;
static int failures;
#define CHECK(x) do { if (!(x)) failures++, printf("line %d: %s\n", __LINE__, #x); } while (0)

void note(const char *text, ...) { (void)text; }
u32 now_ms(void) { return clock_ms; }
void send_packet(const void *packet, u32 bytes)
{
    const XdiSound *h = packet;
    const u32 *pairs = (const u32 *)(h + 1);
    CHECK(bytes == sizeof *h + XDI_PAIRS * 4 && h->magic == XDI_SOUND && h->position == received);
    for (u32 i = 0; i < XDI_PAIRS; i++, received++) {
        if (received && pairs[i] != expected) losses++;
        expected = pairs[i] + 1;
    }
}

static u8 *registers;
static u32 *memory;       // at 0x80000000, the console's RAM
#define RING 0x10000u     // physical
static u32 lengths[32], ring_pairs, played;  // pairs

static void set_list(void)
{
    u32 *list = memory, at = RING;
    ring_pairs = 0;
    for (int i = 0; i < 32; i++) {
        list[i * 2] = lengths[i] ? at : 0;
        list[i * 2 + 1] = lengths[i] * 2 | 0xC0000000u;
        at += lengths[i] * 4, ring_pairs += lengths[i];
    }
}

// The APU has written up to half a ring ahead; the controller has played this much.
static void play(u32 pairs)
{
    for (u32 i = 0; i < pairs; i++, played++) memory[RING / 4 + (played + ring_pairs / 2) % ring_pairs] = played + ring_pairs / 2;
    u32 at = played % ring_pairs, index = 0;
    while (at >= lengths[index]) at -= lengths[index++];
    registers[0x114] = (u8)index;
    *(u16 *)(registers + 0x118) = (u16)((lengths[index] - at) * 2);
}

static void run(const char *name)
{
    set_list();
    played = 0, received = 0, losses = 0;
    play(ring_pairs);
    sound_start();
    for (int i = 0; i < 20000; i++) {
        u32 ms = 1 + (u32)rand() % (ring_pairs / 48 / 2 - 1);  // up to half the ring
        clock_ms += ms;
        play(ms * 48);
        sound_poll();
    }
    // Not sent: the ring before the start, what the first look skips, and an unfilled packet.
    CHECK(!losses && received >= played - ring_pairs - ring_pairs / 2 - XDI_PAIRS);
    u32 before = received;
    clock_ms += 1000, play(48000), sound_poll();  // too late: nothing, rather than old sound
    CHECK(received == before);
    printf("%s: %u pairs, %u jumps\n", name, received, losses);
}

int main(void)
{
    registers = mmap((void *)0xFEC00000, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    memory = mmap((void *)0x80000000, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (registers == MAP_FAILED || memory == MAP_FAILED) return perror("mmap"), 1;
    memset(memory, 0, 256);
    *(u32 *)(registers + 0x110) = 0x100000 - 0x1000;
    u32 *list_at = (u32 *)((u8 *)memory + 0x100000 - 0x1000);
    registers[0x11B] = 1;

    lengths[0] = 2048;  // what every title seen has
    set_list(), memcpy(list_at, memory, 256);
    run("one buffer");
    for (int i = 0; i < 32; i++) lengths[i] = 128;
    set_list(), memcpy(list_at, memory, 256);
    run("32 buffers");
    memset(lengths, 0, sizeof lengths), lengths[0] = 1000, lengths[1] = 500, lengths[2] = 700;
    set_list(), memcpy(list_at, memory, 256);
    run("three buffers");

    registers[0x11B] = 0;
    u32 before = received;
    clock_ms += 5, play(240), sound_poll(), clock_ms += 5, play(240), sound_poll();
    CHECK(received == before);
    printf(failures ? "%d failed\n" : "all good\n", failures);
    return failures != 0;
}
