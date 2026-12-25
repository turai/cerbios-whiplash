// screen.c: find the picture being scanned out and paint into it.
//
// The same registers the hardware (and xemu, hw/xbox/nv2a/nv2a.c) scan out
// from: PCRTC_START is the picture's physical address; the VGA CRTC gives the
// pitch (CR13, CR19 bits 7-5, CR25 bit 5; in 8-byte units), the pixel depth
// (CR28 bits 1-0; 16 bpp is 565 with PRAMDAC_GENERAL_CONTROL bit 12, else
// 555) and the visible line count (CR12, CR07, CR25 bit 1). Front buffers
// are not padded, so the width is the pitch over the pixel size.
#include "overlay.h"

#define NV2A 0xFD000000u
#define PCRTC_START (NV2A + 0x600800)
#define CRTC_INDEX (NV2A + 0x6013D4)
#define CRTC_DATA (NV2A + 0x6013D5)
#define PRAMDAC_GENERAL_CONTROL (NV2A + 0x680600)

static u8 crtc(u8 index)
{
    *(volatile u8 *)CRTC_INDEX = index;
    return *(volatile u8 *)CRTC_DATA;
}

bool screen_find(Screen *screen)
{
    u8 saved = *(volatile u8 *)CRTC_INDEX;
    u32 start = *(volatile u32 *)PCRTC_START;
    u8 c01 = crtc(0x01), c07 = crtc(0x07), c12 = crtc(0x12), c13 = crtc(0x13);
    u8 c19 = crtc(0x19), c25 = crtc(0x25), c28 = crtc(0x28), c2d = crtc(0x2D);
    *(volatile u8 *)CRTC_INDEX = saved;
    u32 control = *(volatile u32 *)PRAMDAC_GENERAL_CONTROL;
    static u32 told[3];  // only when the mode changes
    if (told[0] != (u32)(c01 | c07 << 8 | c12 << 16 | c13 << 24) || told[1] != (u32)(c19 | c25 << 8 | c28 << 16 | c2d << 24) || told[2] != control)
        told[0] = c01 | c07 << 8 | c12 << 16 | c13 << 24, told[1] = c19 | c25 << 8 | c28 << 16 | c2d << 24, told[2] = control,
    note("display: start %x cr01 %x cr07 %x cr12 %x cr13 %x cr19 %x cr25 %x cr28 %x cr2d %x dac %x", start, c01, c07,
         c12, c13, c19, c25, c28, c2d, control);

    u32 pitch = (c13 | (c19 & 0xE0) << 3 | (c25 & 0x20) << 6) << 3;
    u32 depth = c28 & 3;
    u32 bpp = depth == 3 ? 32 : depth == 2 ? (control & 0x1000 ? 16 : 15) : 0;
    u32 height = (c12 | (c07 & 0x02) << 7 | (c07 & 0x40) << 3 | (c25 & 0x02) << 9) + 1;
    if (!bpp || !pitch || height < 200) return false;
    screen->bits = (u8 *)(0x80000000u | (start & 0x0FFFFFFFu));
    screen->pitch = pitch;
    screen->bpp = bpp;
    screen->width = pitch / (bpp == 32 ? 4 : 2);
    screen->height = height;
    note("screen %ux%u, %u bpp, pitch %u, at %x", screen->width, screen->height, bpp, pitch, (u32)screen->bits);
    return screen->width >= 320 && screen->width <= 1920 && height <= 1080;
}

// The buffer on screen now: a title flips between two (or three), so the
// one found at the first open may be the one it is drawing into now.
void screen_current(Screen *screen)
{
    screen->bits = (u8 *)(0x80000000u | (*(volatile u32 *)PCRTC_START & 0x0FFFFFFFu));
}

// The CPU wrote through the cached mapping: push it to memory for scan-out.
void screen_flush(void)
{
    __asm__ volatile("wbinvd" ::: "memory");
}

static inline u32 get(const Screen *s, u8 *p)
{
    if (s->bpp == 32) return *(u32 *)p;
    u32 v = *(u16 *)p;
    if (s->bpp == 16) return (v >> 11 & 31) << 19 | (v >> 5 & 63) << 10 | (v & 31) << 3;
    return (v >> 10 & 31) << 19 | (v >> 5 & 31) << 11 | (v & 31) << 3;
}

static inline void put(const Screen *s, u8 *p, u32 rgb)
{
    if (s->bpp == 32) *(u32 *)p = rgb | 0xFF000000u;
    else if (s->bpp == 16) *(u16 *)p = (u16)((rgb >> 8 & 0xF800) | (rgb >> 5 & 0x07E0) | (rgb >> 3 & 0x1F));
    else *(u16 *)p = (u16)((rgb >> 9 & 0x7C00) | (rgb >> 6 & 0x03E0) | (rgb >> 3 & 0x1F));
}

static inline u32 blend(u32 under, u32 argb)
{
    u32 a = argb >> 24, na = 255 - a;
    u32 rb = ((argb & 0xFF00FF) * a + (under & 0xFF00FF) * na) >> 8 & 0xFF00FF;
    u32 g = ((argb & 0xFF00) * a + (under & 0xFF00) * na) >> 8 & 0xFF00;
    return rb | g;
}

// Darken a rectangle to about a third, keeping a little green.
void screen_dim(const Screen *s, u32 x0, u32 y0, u32 x1, u32 y1)
{
    u32 size = s->bpp == 32 ? 4 : 2;
    for (u32 y = y0; y < y1 && y < s->height; y++) {
        u8 *p = s->bits + y * s->pitch + x0 * size;
        for (u32 x = x0; x < x1 && x < s->width; x++, p += size) put(s, p, blend(get(s, p), 0xA8041004u));
    }
}

void screen_rect(const Screen *s, u32 x0, u32 y0, u32 x1, u32 y1, u32 argb)
{
    u32 size = s->bpp == 32 ? 4 : 2;
    for (u32 y = y0; y < y1 && y < s->height; y++) {
        u8 *p = s->bits + y * s->pitch + x0 * size;
        for (u32 x = x0; x < x1 && x < s->width; x++, p += size) put(s, p, blend(get(s, p), argb));
    }
}

void screen_triangle(const Screen *s, const float *a, const float *b, const float *c, u32 argb)
{
    float minx = a[0], maxx = a[0], miny = a[1], maxy = a[1];
    const float *v[2] = { b, c };
    for (int i = 0; i < 2; i++) {
        if (v[i][0] < minx) minx = v[i][0];
        if (v[i][0] > maxx) maxx = v[i][0];
        if (v[i][1] < miny) miny = v[i][1];
        if (v[i][1] > maxy) maxy = v[i][1];
    }
    int x0 = (int)minx, x1 = (int)maxx + 1, y0 = (int)miny, y1 = (int)maxy + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)s->width) x1 = s->width;
    if (y1 > (int)s->height) y1 = s->height;
    float area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0) return;
    float sign = area > 0 ? 1 : -1;
    u32 size = s->bpp == 32 ? 4 : 2;
    for (int y = y0; y < y1; y++) {
        float py = y + 0.5f;
        u8 *p = s->bits + y * s->pitch + x0 * size;
        for (int x = x0; x < x1; x++, p += size) {
            float px = x + 0.5f;
            float e0 = ((b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0])) * sign;
            float e1 = ((c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0])) * sign;
            float e2 = ((a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0])) * sign;
            if (e0 >= 0 && e1 >= 0 && e2 >= 0) put(s, p, blend(get(s, p), argb));
        }
    }
}

u32 screen_start(void)
{
    return *(volatile u32 *)PCRTC_START & 0x0FFFFFFF;
}

void screen_show(u32 physical)
{
    *(volatile u32 *)PCRTC_START = physical;
}

// Waits for the next vertical blank to begin, by the display's raster
// register: bit 16 is set in the blank (as nouveau reads NV_PCRTC_RASTER),
// bits 0-10 the line; a line count that goes back also means a new frame.
// xemu's register is not a real raster: when no blank shows up in 40 ms,
// waiting is given up for this opening. The first wait logs what it saw.
// It sleeps until about 3 ms before the blank: polling all the time held up the
// mounting of a 2 TB partition from a few seconds to 50 (.27, 2026-12-25).
#define PCRTC_RASTER 0xFD600808
static bool vblank_missing;

void screen_vsync_reset(void)
{
    vblank_missing = false;
}

void screen_wait_vblank(void)
{
    static bool told;
    static u32 blank_line;  // where the blank begins; 0: not seen yet
    if (vblank_missing) return;
    u32 start = KeTickCount, last = *(volatile u32 *)PCRTC_RASTER, lowest = ~0u, highest = 0, blank_seen = 0;
    for (;;) {
        u32 r = *(volatile u32 *)PCRTC_RASTER, line = r & 0x7FF;
        if (line < lowest) lowest = line;
        if (line > highest) highest = line;
        blank_seen |= r & 0x10000;
        bool began = ((r & 0x10000) && !(last & 0x10000)) || line + 64 < (last & 0x7FF);
        if (began) {
            if (r & 0x10000) blank_line = line;
            if (!told) told = true, note("vblank: raster %x (lines %u-%u seen, blank bit %s)", r, lowest, highest, blank_seen ? "yes" : "no");
            return;
        }
        if (KeTickCount - start > 40) {
            note("vblank: none in 40 ms (raster %x, lines %u-%u): not waiting", r, lowest, highest);
            vblank_missing = true;
            return;
        }
        last = r;
        if (blank_line && (r & 0x10000 || line + blank_line / 5 < blank_line)) {
            LARGE_INTEGER interval = { .QuadPart = -10000 };
            KeDelayExecutionThread(KernelMode, FALSE, &interval);
        }
    }
}
