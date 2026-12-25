// encode.c: R5G6B5 pictures to DXT1 blocks, and those to packets (protocol.h).
//
// Made for a 733 MHz Pentium III: a block's two colours are its darkest and
// brightest pixels as they are, so nothing is computed per colour channel but
// a brightness, and MMX does that four pixels at a time. The brightness
// carries the pixel's place in its low bits, so the minimum and the maximum
// also say where they are.
#include <stddef.h>
#include "encode.h"

typedef unsigned long long u64;

#define ROW4(v) ((v) * 0x0001000100010001ull)
static const u64 five_bits __attribute__((aligned(8))) = ROW4(0x1Full), six_bits __attribute__((aligned(8))) = ROW4(0x3Full);
static const u64 places[4] __attribute__((aligned(8))) = {
    0x0003000200010000ull, 0x0007000600050004ull, 0x000B000A00090008ull, 0x000F000E000D000Cull,
};
#define NOT_LOWEST 0xF7DEF7DEu  // R5G6B5 without each channel's lowest bit
#define NARROW 10  // brightness (0-219): below it the colours may differ more than the brightness

static u16 spread[256];  // bit n to bit 2n

void encode_init(void)
{
    for (u32 i = 0; i < 256; i++) {
        spread[i] = 0;
        for (u32 b = 0; b < 8; b++) spread[i] |= (u16)((i >> b & 1) << (2 * b));
    }
}

// The indices for levels in 16 bits each: bit masks of the pixels above the
// first, second and third threshold. DXT1 with the brighter colour first:
// 0 is the bright one, 2 and 3 lie between, 1 is the dark one.
static u32 indices(u32 above1, u32 above2, u32 above3)
{
    u32 low = ~above2 & 0xFFFF, high = above1 & ~above3;
    return (spread[low & 255] | (u32)spread[low >> 8] << 16) | (spread[high & 255] | (u32)spread[high >> 8 & 255] << 16) << 1;
}

// DXT1's four-colour mode wants the larger number first.
static void put_block(u32 out[2], u32 bright, u32 dark, u32 index)
{
    if (bright > dark) {
        out[0] = bright | dark << 16;
        out[1] = index;
    } else if (bright < dark) {
        out[0] = dark | bright << 16;
        out[1] = index ^ 0x55555555;
    } else {
        out[0] = bright | dark << 16;
        out[1] = 0;
    }
}

/* Colours of about the same brightness (red text on green): the same by red
 * against blue, green against both or the brightness after all, whichever
 * spreads them most. Seldom needed, so plain C. */
static void encode_by_hue(const u16 *pixels, u32 pitch, u32 out[2])
{
    int value[3][16], low[3] = { 1000, 1000, 1000 }, high[3] = { -1000, -1000, -1000 }, low_at[3] = { 0 }, high_at[3] = { 0 };
    for (int i = 0; i < 16; i++) {
        u32 p = ((const u16 *)((const u8 *)pixels + (u32)(i >> 2) * pitch))[i & 3];
        int r = p >> 11, g = p >> 5 & 63, b = p & 31;
        value[0][i] = 2 * (r - b), value[1][i] = g - r - b, value[2][i] = 2 * (r + g) + b;
        for (int k = 0; k < 3; k++) {
            if (value[k][i] < low[k]) low[k] = value[k][i], low_at[k] = i;
            if (value[k][i] > high[k]) high[k] = value[k][i], high_at[k] = i;
        }
    }
    int k = 0;
    for (int i = 1; i < 3; i++)
        if (high[i] - low[i] > high[k] - low[k]) k = i;
    int range = high[k] - low[k];
    u32 above[3] = { 0 };
    for (int i = 0; i < 16; i++) {
        int from_low = (value[k][i] - low[k]) * 6;
        for (int t = 0; t < 3; t++) above[t] |= (u32)(from_low > range * (2 * t + 1)) << i;
    }
#define PIXEL(at) ((const u16 *)((const u8 *)pixels + (u32)((at) >> 2) * pitch))[(at) & 3]
    put_block(out, PIXEL(high_at[k]), PIXEL(low_at[k]), indices(above[0], above[1], above[2]));
}

void encode_block(const u16 *pixels, u32 pitch, u32 out[2])
{
    u64 bright[4] __attribute__((aligned(8)));  // the 16 pixels' brightness
    u32 low, high, differ, differ2;
    const u8 *line = (const u8 *)pixels;
    // mm6, mm7: minimum and maximum; mm4: the first pixel, four times; mm5: bits any pixel differs from it in.
    // Brightness: 2 (red + green) + blue, close enough to the eye's 30:59:11.
    __asm__("movq %0, %%mm4\n\t"
            "pshufw $0, %%mm4, %%mm4\n\t"
            "pxor %%mm5, %%mm5\n\t"
            "pcmpeqw %%mm6, %%mm6\n\t"
            "psrlw $1, %%mm6\n\t"  // 7FFF
            "pxor %%mm7, %%mm7" ::"m"(*(const u64 *)line) : "mm4", "mm5", "mm6", "mm7");
    for (int y = 0; y < 4; y++, line += pitch)
        __asm__("movq %1, %%mm0\n\t"
                "movq %%mm0, %%mm1\n\t"
                "movq %%mm0, %%mm2\n\t"
                "movq %%mm0, %%mm3\n\t"
                "psrlw $11, %%mm1\n\t"
                "psrlw $5, %%mm2\n\t"
                "pxor %%mm4, %%mm3\n\t"
                "pand %3, %%mm2\n\t"
                "por %%mm3, %%mm5\n\t"
                "paddw %%mm2, %%mm1\n\t"
                "pand %4, %%mm0\n\t"
                "paddw %%mm1, %%mm1\n\t"
                "paddw %%mm0, %%mm1\n\t"
                "movq %%mm1, %0\n\t"
                "psllw $4, %%mm1\n\t"
                "por %2, %%mm1\n\t"
                "pminsw %%mm1, %%mm6\n\t"
                "pmaxsw %%mm1, %%mm7"
                : "=m"(bright[y])
                : "m"(*(const u64 *)line), "m"(places[y]), "m"(six_bits), "m"(five_bits)
                : "mm0", "mm1", "mm2", "mm3", "mm4", "mm5", "mm6", "mm7");
    __asm__("pshufw $0x0E, %%mm6, %%mm0\n\t"
            "pshufw $0x0E, %%mm7, %%mm1\n\t"
            "pminsw %%mm0, %%mm6\n\t"
            "pmaxsw %%mm1, %%mm7\n\t"
            "pshufw $1, %%mm6, %%mm0\n\t"
            "pshufw $1, %%mm7, %%mm1\n\t"
            "pminsw %%mm0, %%mm6\n\t"
            "pmaxsw %%mm1, %%mm7\n\t"
            "movd %%mm6, %0\n\t"
            "movd %%mm7, %1\n\t"
            "movd %%mm5, %2\n\t"
            "psrlq $32, %%mm5\n\t"
            "movd %%mm5, %3"
            : "=r"(low), "=r"(high), "=r"(differ), "=r"(differ2)::"mm0", "mm1", "mm5", "mm6", "mm7");
    low &= 0xFFFF, high &= 0xFFFF;

    if (!((differ | differ2) & NOT_LOWEST)) {  // as good as one colour
        put_block(out, pixels[0], pixels[0], 0);
        return;
    }
    u32 dark = low >> 4, range = (high >> 4) - dark;
    if (range < NARROW) {
        encode_by_hue(pixels, pitch, out);
        return;
    }

    // Above 1/6, 1/2 and 5/6 of the way from the darkest to the brightest.
    u32 t1 = dark + (range * 43 >> 8), t2 = dark + (range >> 1), t3 = dark + (range * 213 >> 8), a, b, c, a2, b2, c2;
    __asm__("movd %0, %%mm4\n\t"
            "movd %1, %%mm5\n\t"
            "movd %2, %%mm6\n\t"
            "pshufw $0, %%mm4, %%mm4\n\t"
            "pshufw $0, %%mm5, %%mm5\n\t"
            "pshufw $0, %%mm6, %%mm6" ::"r"(t1), "r"(t2), "r"(t3) : "mm4", "mm5", "mm6");
#define LEVELS(a, b, c, y)                                                                                             \
    __asm__("movq %3, %%mm0\n\t"                                                                                       \
            "movq %4, %%mm1\n\t"                                                                                       \
            "movq %%mm0, %%mm2\n\t"                                                                                    \
            "movq %%mm1, %%mm3\n\t"                                                                                    \
            "pcmpgtw %%mm4, %%mm2\n\t"                                                                                 \
            "pcmpgtw %%mm4, %%mm3\n\t"                                                                                 \
            "packsswb %%mm3, %%mm2\n\t"                                                                                \
            "pmovmskb %%mm2, %0\n\t"                                                                                   \
            "movq %%mm0, %%mm2\n\t"                                                                                    \
            "movq %%mm1, %%mm3\n\t"                                                                                    \
            "pcmpgtw %%mm5, %%mm2\n\t"                                                                                 \
            "pcmpgtw %%mm5, %%mm3\n\t"                                                                                 \
            "packsswb %%mm3, %%mm2\n\t"                                                                                \
            "pmovmskb %%mm2, %1\n\t"                                                                                   \
            "pcmpgtw %%mm6, %%mm0\n\t"                                                                                 \
            "pcmpgtw %%mm6, %%mm1\n\t"                                                                                 \
            "packsswb %%mm1, %%mm0\n\t"                                                                                \
            "pmovmskb %%mm0, %2"                                                                                       \
            : "=&r"(a), "=&r"(b), "=&r"(c) : "m"(bright[y]), "m"(bright[y + 1])                                       \
            : "mm0", "mm1", "mm2", "mm3", "mm4", "mm5", "mm6")
    LEVELS(a, b, c, 0);
    LEVELS(a2, b2, c2, 2);
    put_block(out, PIXEL(high & 15), PIXEL(low & 15), indices(a | a2 << 8, b | b2 << 8, c | c2 << 8));
}

// --- packets -----------------------------------------------------------------------

void encode_begin(Encoder *e, u32 frame, u32 time_ms, u32 width, u32 height)
{
    e->packet.header = (XdiVideo){ XDI_VIDEO, frame, time_ms, (u16)width, (u16)height, 0, 0 };
    e->used = 0;
    e->run_at = 0;
    e->next = 0;
}

static void flush(Encoder *e, int last)
{
    if (!e->used) e->used = sizeof(XdiVideo);  // a frame like the one before: a header alone
    e->packet.header.last = (u16)last;
    e->send(&e->packet, e->used);
    e->used = 0;
    e->run_at = 0;
}

// Another block for the run being filled, or a new one: kind's count goes up,
// and there are bytes more. False: the packet is full.
static int add(Encoder *e, u32 kind, u32 bytes)
{
    u8 *run = e->run_at ? &e->packet.bytes[e->run_at] : NULL;
    if (run && (*run & 0xC0) == kind && (*run & 0x3F) != XDI_RUN - 1) {
        if (e->used + bytes > XDI_PACKET) return 0;
        ++*run;
        return 1;
    }
    if (e->used + 1 + bytes > XDI_PACKET) return 0;
    e->run_at = e->used++;
    e->packet.bytes[e->run_at] = (u8)kind;
    return 1;
}

static void begin_packet(Encoder *e, u32 block)
{
    e->packet.header.first = (u16)block;
    e->used = sizeof(XdiVideo);
    e->run_at = 0;
    e->next = block;
}

// Blocks nobody needs since the packet's last one. Many of them: 1 byte per 64.
static int skip_to(Encoder *e, u32 block)
{
    while (e->next < block) {
        u32 count = block - e->next < XDI_RUN ? block - e->next : XDI_RUN;
        if (e->used + 1 > XDI_PACKET) return 0;
        e->run_at = e->used++;
        e->packet.bytes[e->run_at] = (u8)(XDI_SKIP | (count - 1));
        e->next += count;
    }
    return 1;
}

static int put_flat(Encoder *e, u16 colour)
{
    u8 *run = e->run_at ? &e->packet.bytes[e->run_at] : NULL;
    u32 kind = run ? *run & 0xC0u : XDI_SKIP;
    if ((kind == XDI_FLAT || kind == XDI_SAME) && e->last_flat == colour) {
        if (kind == XDI_SAME) {
            if ((*run & 0x3F) != XDI_RUN - 1) {
                ++*run;
                return 1;
            }
            if (!add(e, XDI_SAME, 2)) return 0;  // the last one is full: a new run, with its colour
        } else if ((*run & 0x3F) == 0) {
            *run = XDI_SAME | 1;  // the second of its colour
            return 1;
        } else {
            // the run's last block and this one begin a run of their own
            if (e->used + 1 > XDI_PACKET) return 0;
            --*run;
            e->run_at = e->used - 2;
            e->used++;
            e->packet.bytes[e->run_at] = XDI_SAME | 1;
            e->packet.bytes[e->run_at + 1] = (u8)colour;
            e->packet.bytes[e->run_at + 2] = (u8)(colour >> 8);
            return 1;
        }
    } else if (!add(e, XDI_FLAT, 2)) {
        return 0;
    }
    e->packet.bytes[e->used++] = (u8)colour;
    e->packet.bytes[e->used++] = (u8)(colour >> 8);
    e->last_flat = colour;
    return 1;
}

static int put(Encoder *e, u32 at, const u32 block[2])
{
    if (!skip_to(e, at)) return 0;
    if (!block[1] && (block[0] & 0xFFFF) == block[0] >> 16) return put_flat(e, (u16)block[0]);
    if (!add(e, XDI_BLOCKS, 8)) return 0;
    u32 *out = (u32 *)&e->packet.bytes[e->used];  // unaligned is fine on x86
    out[0] = block[0], out[1] = block[1];
    e->used += 8;
    return 1;
}

void encode_row(Encoder *e, const u16 *pixels, u32 pitch, u32 row, int all)
{
    u32 blocks = e->packet.header.width / 4u, at = row * blocks;
    u32 *sent = e->sent + at * 2;
    for (u32 x = 0; x < blocks; x++, at++, sent += 2) {
        u32 block[2];
#ifndef XDI_TEST
        __asm__ volatile("prefetchnta %0" ::"m"(pixels[x * 4 + 16]));  // the next 32 bytes, of the first line
        __asm__ volatile("prefetchnta %0" ::"m"(*(const u16 *)((const u8 *)&pixels[x * 4 + 16] + pitch)));
        __asm__ volatile("prefetchnta %0" ::"m"(*(const u16 *)((const u8 *)&pixels[x * 4 + 16] + 2 * pitch)));
        __asm__ volatile("prefetchnta %0" ::"m"(*(const u16 *)((const u8 *)&pixels[x * 4 + 16] + 3 * pitch)));
#endif
        encode_block(pixels + x * 4, pitch, block);
        if (!all && block[0] == sent[0] && block[1] == sent[1]) continue;
        sent[0] = block[0], sent[1] = block[1];
        if (!e->used) begin_packet(e, at);
        if (!put(e, at, block)) {
            flush(e, 0);
            begin_packet(e, at);
            put(e, at, block);
        }
        e->next = at + 1;
    }
    __asm__ volatile("emms");
}

void encode_end(Encoder *e) { flush(e, 1); }
