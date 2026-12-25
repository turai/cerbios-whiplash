// screen.c: find the picture being scanned out and paint into it.
//
// The same registers the hardware (and xemu, hw/xbox/nv2a/nv2a.c) scan out
// from: PCRTC_START is the picture's physical address; the VGA CRTC gives the
// pitch (CR13, CR19 bits 7-5, CR25 bit 5; in 8-byte units), the pixel depth
// (CR28 bits 1-0; 16 bpp is 565 with PRAMDAC_GENERAL_CONTROL bit 12, else
// 555) and the visible line count (CR12, CR07, CR25 bit 1). The width is the
// pitch over the pixel size, or what CR01 shows of it (in 8 pixels, less 1) when
// that is less: Ninja Gaiden Black and Dead or Alive show 720 of 768.
#include "overlay.h"

#define NV2A 0xFD000000u
#define PCRTC_START (NV2A + 0x600800)
#define CRTC_INDEX (NV2A + 0x6013D4)
#define CRTC_DATA (NV2A + 0x6013D5)
#define PRAMDAC_GENERAL_CONTROL (NV2A + 0x680600)

/* The picture for the CPU: through the kernel's write-combined view of all
 * memory at 0xF0000000 (PDEs 0xC0300F00 on), which goes by the graphics chip
 * and its tiling, as the display and the GPU do. A game's screen may lie in a
 * tiled region (Halo 2's at 480p, the dashboard's at 720p): through the cached
 * view at 0x80000000 the CPU sees and paints it scrambled. Reads are slow here. */
#define TILED_VIEW 0xF0000000u

static u8 *picture(u32 start)
{
    return (u8 *)(TILED_VIEW | (start & 0x0FFFFFFFu));
}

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
    screen->bits = picture(start);
    screen->pitch = pitch;
    screen->bpp = bpp;
    screen->width = pitch / (bpp == 32 ? 4 : 2);
    u32 shown = (c01 + 1u) * 8;
    if (shown >= 320 && shown < screen->width) screen->width = shown;
    screen->height = height;
    note("screen %ux%u, %u bpp, pitch %u, at %x", screen->width, screen->height, bpp, pitch, (u32)screen->bits);
    return screen->width >= 320 && screen->width <= 1920 && height <= 1080;
}

// The buffer on screen now: a title flips between two (or three), so the
// one found at the first open may be the one it is drawing into now.
void screen_current(Screen *screen)
{
    screen->bits = picture(*(volatile u32 *)PCRTC_START);
}

// --- the title's brightness curve ----------------------------------------------------
// The DAC looks every colour up in 256 entries of red, green and blue, which a
// title sets for its brightness option (Counter-Strike: the menu came out glaring).

#define DAC_READ_INDEX (NV2A + 0x6813C7)
#define DAC_WRITE_INDEX (NV2A + 0x6813C8)
#define DAC_DATA (NV2A + 0x6813C9)
static u8 ramp[256][3];  // the title's
static bool ramp_own;    // it is not the straight one
static int ramp_in;      // what is set, 0 to 256

// The flags in a register, not left on the stack: the compiler does not know
// that it moved (Counter-Strike rebooted: the loop's end was read from the wrong place).
static inline u32 interrupts_off(void)
{
    u32 flags;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
    return flags;
}
static inline void interrupts_back(u32 flags) { __asm__ volatile("pushl %0; popfl" :: "r"(flags) : "memory", "cc"); }

void screen_gamma_keep(void)
{
    ramp_own = false, ramp_in = 0;
    for (u32 i = 0; i < 256; i += 32) {  // in parts: the title's interrupts set it too
        u32 flags = interrupts_off();
        *(volatile u8 *)DAC_READ_INDEX = (u8)i;
        for (u32 k = i; k < i + 32; k++)
            for (int c = 0; c < 3; c++) ramp[k][c] = *(volatile u8 *)DAC_DATA;
        interrupts_back(flags);
    }
    int off = 0;
    for (u32 i = 0; i < 256; i++)
        for (int c = 0; c < 3; c++) {
            int d = ramp[i][c] - (int)i;
            if (d < 0) d = -d;
            if (d > off) off = d;
        }
    // Dark at the top: not a curve (or not readable), left alone.
    ramp_own = off > 2 && ramp[255][0] > 64 && ramp[255][1] > 64 && ramp[255][2] > 64;
    note("brightness curve at 64, 128, 192: %u %u %u%s", ramp[64][1], ramp[128][1], ramp[192][1],
         ramp_own ? ": set straight for the menu" : "");
}

void screen_gamma(float in)
{
    int part = in <= 0 ? 0 : in >= 1 ? 256 : (int)(in * 256);
    if (!ramp_own || part == ramp_in) return;
    ramp_in = part;
    for (u32 i = 0; i < 256; i += 32) {
        u32 flags = interrupts_off();
        *(volatile u8 *)DAC_WRITE_INDEX = (u8)i;
        for (u32 k = i; k < i + 32; k++)
            for (int c = 0; c < 3; c++) *(volatile u8 *)DAC_DATA = (u8)(ramp[k][c] + ((int)k - ramp[k][c]) * part / 256);
        interrupts_back(flags);
    }
}

// --- the video layer ----------------------------------------------------------------
// The chip shows video in a layer of its own over the picture, and so over the
// menu, which was open but not seen (Forza's videos).

#define PVIDEO_BUFFER (NV2A + 0x8700)    // bits 0 and 4: which of the two it shows
#define PVIDEO_STOP (NV2A + 0x8704)      // bit 0: off
#define PVIDEO_SIZE_OUT (NV2A + 0x8950)  // on the screen, of buffer 0 and 1: height << 16 | width
static bool video_off;
static u32 video_buffer;

void screen_video_stop(void)
{
    u32 stop = *(volatile u32 *)PVIDEO_STOP, buffer = *(volatile u32 *)PVIDEO_BUFFER;
    u32 size0 = *(volatile u32 *)PVIDEO_SIZE_OUT, size1 = *(volatile u32 *)(PVIDEO_SIZE_OUT + 4);
    video_off = !(stop & 1) && (buffer & 0x11);
    if (stop || buffer || size0 || size1)
        note("video layer: stop %x, buffer %x, sizes %x %x%s", stop, buffer, size0, size1, video_off ? ": off for the menu" : "");
    if (!video_off) return;
    video_buffer = buffer;
    *(volatile u32 *)PVIDEO_STOP = 1;
}

void screen_video_back(void)
{
    if (!video_off) return;
    video_off = false;
    *(volatile u32 *)PVIDEO_STOP = 0;
    *(volatile u32 *)PVIDEO_BUFFER = video_buffer;
}

// The CPU's last writes may still wait in its write-combining buffers: out to memory.
void screen_flush(void)
{
    __asm__ volatile("sfence" ::: "memory");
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

void screen_over(const Screen *s, u32 x, u32 y, const u32 *argb, u32 n)
{
    u32 size = s->bpp == 32 ? 4 : 2;
    u8 *p = s->bits + y * s->pitch + x * size;
    for (u32 i = 0; i < n; i++, p += size) {
        u32 a = argb[i] >> 24, left = 256 - a - (a >> 7);
        if (!argb[i]) continue;
        u32 under = left ? get(s, p) : 0;
        u32 rb = ((under & 0xFF00FF) * left >> 8 & 0xFF00FF) + (argb[i] & 0xFF00FF);
        u32 g = ((under & 0xFF00) * left >> 8 & 0xFF00) + (argb[i] & 0xFF00);
        if (rb & 0x1000000) rb = (rb & 0xFFFF) | 0xFF0000;
        if (rb & 0x100) rb = (rb & 0xFF0000) | 0xFF;
        if (g & 0x10000) g = 0xFF00;
        put(s, p, rb | g);
    }
}

void screen_cover(const Screen *s, u32 x, u32 y, const u8 *cover, u32 n, u32 argb)
{
    static const u8 bits[16] = { 0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4 };
    u32 size = s->bpp == 32 ? 4 : 2, shade[9];
    for (u32 i = 0; i < 9; i++) shade[i] = (argb & 0xFFFFFF) | (argb >> 24) * i / 8 << 24;
    u8 *p = s->bits + y * s->pitch + x * size;
    for (u32 i = 0; i < n; i++, p += size)
        if (cover[i]) put(s, p, blend(get(s, p), shade[bits[cover[i] & 15] + bits[cover[i] >> 4]]));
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
