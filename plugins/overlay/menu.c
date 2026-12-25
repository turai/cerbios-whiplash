// menu.c: the menu itself: tabs on LT/RT, rows on
// the D-pad, A acts, B closes. Laid out in the approved mockup's 1280x960
// design pixels, scaled to the screen height and centred.
//
// It paints straight into the picture on screen (the title is paused). The
// first paint dims the picture and lays the cached frame and orb over it;
// the parts that change afterwards (header text, list, hint) are kept as
// they were then and put back before each repaint.
#include "overlay.h"
#include "../ini.h"
#include "render.h"  // r_sqrt
#include "../cerbios.h"

#define POLL_MS 16
#define FRAME_MS 16  // the GPU view: up to about 60 frames a second
#define REFRESH_MS 1000
#define BROWSE_REFRESH_MS 250  // the server's list may have come
#define OPEN_GAP_MS 200  // without the opening buttons, before they count again
#define MAX_ROWS 32  // a tab's rows at most
#define SLOTS 7      // shown at once; the list scrolls (a chevron in the end rows says so)
#define VALUE 32

#define LIME 0xFFC8FF6Eu
#define TEXT 0xFFE1FFC8u
// The dash's list text materials (xboxdash.xbe, R G B A bytes): NavType,
// and HilightedType on the focused button.
#define ROW_TEXT 0xB2BEFA5Eu
#define DIM 0xFF96D25Au
#define BAR 0xC8BEF03Cu
#define ON_BAR 0xFF032C00u
#define XBOX_GREEN 0xFF8CC919u  // the dash's XBOXgreen: BACK and SELECT by the pods

#define SMC_ADDRESS 0x20
#define SMC_CPU_TEMP 0x09
#define SMC_BOARD_TEMP 0x0A
#define SMC_FAN_SPEED 0x10
#define SMC_POWER 0x02
#define SMC_POWER_OFF 0x80

// --- input --------------------------------------------------------------------

// A stick as the D-pad, the way it points most: 1 up, 2 down, 4 left, 8 right.
// Past STICK_ON it counts, until back under STICK_OFF.
#define STICK_ON 18000
#define STICK_OFF 11000
static u8 stick_way(const volatile USBPAD_PAD *pad, u32 at, u8 before)
{
    int x = (short)(pad->report[at] | pad->report[at + 1] << 8), y = (short)(pad->report[at + 2] | pad->report[at + 3] << 8);
    int ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    if (before & 3 && ay > STICK_OFF && (y > 0) == (before == 1)) return before;
    if (before & 12 && ax > STICK_OFF && (x > 0) == (before == 8)) return before;
    if (ax < STICK_ON && ay < STICK_ON) return 0;
    return ay >= ax ? (y > 0 ? 1 : 2) : x > 0 ? 8 : 4;
}

Buttons pad_buttons(const USBPAD *usb)
{
    static u8 ways[USBPAD_PLAYERS][2];
    Buttons b = { 0 };
    for (int p = 0; p < USBPAD_PLAYERS; p++) {
        const volatile USBPAD_PAD *pad = &usb->pads[p];
        if (!pad->present) {
            ways[p][0] = ways[p][1] = 0;
            continue;
        }
        for (u32 s = 0; s < 2; s++) {  // left, right
            u8 way = ways[p][s] = stick_way(pad, 12 + 4 * s, ways[p][s]);
            b.up |= way == 1, b.down |= way == 2, b.left |= way == 4, b.right |= way == 8;
        }
        u8 digital = pad->report[2];
        bool white = pad->report[PAD_WHITE] > 0x40;
        b.open |= pad->guide || ((digital & PAD_BACK) && white);
        b.up |= (digital & PAD_UP) != 0;
        b.down |= (digital & PAD_DOWN) != 0;
        b.left |= (digital & PAD_LEFT) != 0;
        b.right |= (digital & PAD_RIGHT) != 0;
        b.a |= pad->report[PAD_A] > 0x40;
        b.b |= pad->report[PAD_B] > 0x40;
        b.x |= pad->report[PAD_X] > 0x40;
        b.black |= pad->report[PAD_BLACK] > 0x40;
        b.lt |= pad->report[PAD_LT] > 0x40;
        b.rt |= pad->report[PAD_RT] > 0x40;
        b.any |= pad->guide || digital || white || b.a || b.b || b.x || b.black || b.lt || b.rt ||
                 pad->report[PAD_Y] > 0x40;
    }
    return b;
}

// --- text helpers ---------------------------------------------------------------

typedef struct Text { char s[VALUE]; u32 n; } Text;

static void add(Text *t, const char *s)
{
    while (*s && t->n + 1 < VALUE) t->s[t->n++] = *s++;
    t->s[t->n] = 0;
}

static void add_number(Text *t, u32 v, int width)
{
    char digits[10];
    int d = 0;
    do digits[d++] = (char)('0' + v % 10); while ((v /= 10) && d < 10);
    while (d < width) digits[d++] = '0';
    while (d && t->n + 1 < VALUE) t->s[t->n++] = digits[--d];
    t->s[t->n] = 0;
}

// --- the tabs -------------------------------------------------------------------------

typedef struct Row {
    const char *name;
    Text value;
    const char *hint;   // shown when the row is selected
    void (*act)(void);  // A; NULL: nothing to do
    const OVERLAY_ITEM *item;  // a plugin's switch: A flips it
    bool active;  // can be selected (an action, a switch, a plugin's active row); else plain information
} Row;
#define NO_ROW 0xFFu  // Menu.row when no row on the tab can be selected

typedef struct Tab {
    const char *name;
    u32 (*fill)(Row *rows, const Screen *screen);  // the rows now; returns their count
    const OVERLAY_TAB *plugin;  // a plugin's tab, or browse.c's: its fill, press, adjust, icon (fill above is NULL)
    u32 icon;                   // OVERLAY_ICON_* of the overlay's own tabs
} Tab;

static u8 smc(u8 command)
{
    ULONG value = 0;
    return NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, command, FALSE, &value)) ? (u8)value : 0;
}

bool log_timing;  // OVERLAY_LOG
static bool gpu_mode;
static bool color_buttons;  // hint icons in the pad's colours (else the dash's lime)
static bool noisy_camera;   // the dash's camera sway, as the stock dash has it (OVERLAY_NOISY_CAMERA = False: still)

void menu_init(void)
{
    // Cerbios' build check reads a string the UIX dashboard later overwrites:
    // done once at plugin start (its result is kept per file, so here).
    cerbios_supported();
    launch_init();
    char *ini = ini_load();
    log_timing = ini_bool(ini, "OVERLAY_LOG", false);
    gpu_mode = ini_bool(ini, "OVERLAY_GPU", false);
    color_buttons = ini_bool(ini, "OVERLAY_COLOR_BUTTONS", false);
    noisy_camera = ini_bool(ini, "OVERLAY_NOISY_CAMERA", true);
    browse_init(ini);
    ini_free(ini);
}

// view.c is built with SSE (view.cflags): only if the kernel has it on
// (CR4.OSFXSR: FXSAVE keeps the XMM registers across thread switches).
static bool sse_enabled(void)
{
    static bool told;
    u32 cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    bool on = cr4 & 0x200;
    if (!told) told = true, note("cr4 %x: SSE %s", cr4, on ? "on" : "off, no gpu view");
    return on;
}

static bool cerbios_readable(void)
{
    return cerbios_supported() && MmIsAddressValid((void *)&CerbiosCpuHz);
}

// What the disk says about itself (smart.c); no row for what it does not say.
static u32 disk_rows(Row *r)
{
    const Smart *s = smart_values();
    u32 n = 0;
    if (!s || (s->failing == SMART_NONE && s->hours == SMART_NONE)) return 0;
    r[n].name = "Disk health", add(&r[n].value, s->failing == SMART_NONE ? "unknown" : s->failing ? "failing" : "OK"), n++;
    if (s->life != SMART_NONE) r[n].name = "  SSD life left", add_number(&r[n].value, s->life, 1), add(&r[n].value, "%"), n++;
    if (s->written != SMART_NONE) {
        bool tb = s->written >= 1000;
        r[n].name = "  Data written", add_number(&r[n].value, tb ? s->written / 1000 : s->written, 1);
        if (tb) add(&r[n].value, "."), add_number(&r[n].value, s->written / 100 % 10, 1);
        add(&r[n].value, tb ? " TB" : " GB"), n++;
    }
    if (s->bad != SMART_NONE) {
        r[n].name = "  Bad sectors", add_number(&r[n].value, s->bad, 1);
        if (s->pending != SMART_NONE && s->pending) add(&r[n].value, " + "), add_number(&r[n].value, s->pending, 1), add(&r[n].value, " pending");
        n++;
    }
    if (s->hours != SMART_NONE) r[n].name = "  Power-on time", add_number(&r[n].value, s->hours, 1), add(&r[n].value, " h"), n++;
    if (s->cycles != SMART_NONE) r[n].name = "  Power cycles", add_number(&r[n].value, s->cycles, 1), n++;
    return n;
}

static u32 system_rows(Row *r, const Screen *screen)
{
    u32 n = 0;
    r[n].name = "CPU";
    add_number(&r[n].value, smc(SMC_CPU_TEMP), 1), add(&r[n].value, " \xb0" "C");
    n++;
    r[n].name = "Board";
    add_number(&r[n].value, smc(SMC_BOARD_TEMP), 1), add(&r[n].value, " \xb0" "C");
    n++;
    const Smart *disk = smart_values();  // NULL: about to come
    if (!disk || disk->celsius != SMART_NONE || disk->failing == 1) {
        r[n].name = "Disk";
        if (!disk) add(&r[n].value, "...");
        else if (disk->celsius != SMART_NONE) add_number(&r[n].value, disk->celsius, 1), add(&r[n].value, " \xb0" "C");
        if (disk && disk->failing == 1) add(&r[n].value, r[n].value.n ? ", failing" : "failing");
        n++;
    }
    r[n].name = "Fan";
    add_number(&r[n].value, smc(SMC_FAN_SPEED) * 2, 1), add(&r[n].value, "%");
    n++;
    MM_STATISTICS memory = { .Length = sizeof memory };
    if (NT_SUCCESS(MmQueryStatistics(&memory))) {
        r[n].name = "Free RAM";
        u32 free_kb = memory.AvailablePages * 4, total_mb = memory.TotalPhysicalPages * 4 / 1024;
        add_number(&r[n].value, free_kb / 1024, 1), add(&r[n].value, ".");
        add_number(&r[n].value, free_kb % 1024 * 10 / 1024, 1), add(&r[n].value, " of ");
        add_number(&r[n].value, total_mb, 1), add(&r[n].value, " MB");
        n++;
    }
    if (cerbios_readable() && CerbiosCpuHz) {
        r[n].name = "CPU clock";
        add_number(&r[n].value, CerbiosCpuHz / 1000000, 1), add(&r[n].value, " MHz");
        n++;
    }
    r[n].name = "Video";
    add_number(&r[n].value, screen->width, 1), add(&r[n].value, "x");
    add_number(&r[n].value, screen->height, 1), add(&r[n].value, screen->bpp == 32 ? ", 32-bit" : ", 16-bit");
    n++;
    // Not KeTickCount: that skips menu time. 100 ns units / 10^7 (divl: no
    // 64-bit division helper here; the quotient fits for 13 years).
    ULONGLONG t = KeQueryInterruptTime();
    u32 seconds, rest;
    __asm__("divl %4" : "=a"(seconds), "=d"(rest) : "a"((u32)t), "d"((u32)(t >> 32)), "rm"(10000000u));
    (void)rest;
    r[n].name = "Uptime";
    add_number(&r[n].value, seconds / 3600, 1), add(&r[n].value, ":");
    add_number(&r[n].value, seconds / 60 % 60, 2), add(&r[n].value, ":");
    add_number(&r[n].value, seconds % 60, 2);
    n++;
    return n + disk_rows(r + n);
}

static void to_dashboard(void) { launch_path(""); }
static void reboot(void) { HalReturnToFirmware(HalRebootRoutine); }
static void power_off(void) { HalWriteSMBusValue(SMC_ADDRESS, SMC_POWER, FALSE, SMC_POWER_OFF); }

static u32 power_rows(Row *r, const Screen *screen)
{
    (void)screen;
    r[0] = (Row){ "Dashboard", { 0 }, "[A] quit to the dashboard", to_dashboard };
    r[1] = (Row){ "Reboot", { 0 }, "[A] reboot the console", reboot };
    r[2] = (Row){ "Power off", { 0 }, "[A] switch the console off", power_off };
    return 3;
}

// --- plugins' switches (api.h) --------------------------------------------------

static OVERLAY_ITEM items[OVERLAY_MAX_ITEMS];
static volatile u32 item_count;

bool overlay_add(const OVERLAY_ITEM *item)
{
    if (item_count >= OVERLAY_MAX_ITEMS || !item->name || !item->get || !item->set) return false;
    items[item_count] = *item;
    item_count++;
    note("switch added: %s", item->name);
    return true;
}

static u32 switch_rows(Row *r, bool restart)
{
    u32 n = 0;
    for (u32 i = 0; i < item_count && n < MAX_ROWS; i++) {
        const OVERLAY_ITEM *item = &items[i];
        if ((item->when == OVERLAY_RESTART) != restart) continue;
        r[n].name = item->name;
        r[n].item = item;
        add(&r[n].value, item->get(item->context) ? "on" : "off");
        r[n].hint = item->when == OVERLAY_LIVE ? "[A] switch, takes effect now"
                    : item->when == OVERLAY_NEXT_LOAD ? "[A] switch, from the next load"
                                                      : "[A] switch, restart the game";
        n++;
    }
    return n;
}

// --- plugins' tabs and icons (api.h) ----------------------------------------------

static const OVERLAY_TAB *plugin_tabs[OVERLAY_MAX_TABS];  // the plugins' own (kept by pointer)
static volatile u32 plugin_tab_count;
static OVERLAY_ICON icons[OVERLAY_MAX_ICONS];
static volatile u32 icon_count;

bool overlay_add_tab(const OVERLAY_TAB *tab)
{
    if (plugin_tab_count >= OVERLAY_MAX_TABS || !tab->name || !tab->fill) return false;
    plugin_tabs[plugin_tab_count] = tab;
    plugin_tab_count++;
    note("tab added: %s", tab->name);
    return true;
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

bool overlay_add_icon(const OVERLAY_ICON *icon)
{
    if (icon_count >= OVERLAY_MAX_ICONS || !icon->name || !icon->draw || same(icon->name, "orb")) return false;
    for (u32 i = 0; i < icon_count; i++)
        if (same(icons[i].name, icon->name)) return false;
    icons[icon_count] = *icon;
    icon_count++;
    note("icon added: %s", icon->name);
    return true;
}

const OVERLAY_ICON *overlay_icon(const char *name)
{
    for (u32 i = 0; name && i < icon_count; i++)
        if (same(icons[i].name, name)) return &icons[i];
    return NULL;  // the orb
}

static u32 plugin_rows(Row *r, const OVERLAY_TAB *tab)
{
    static OVERLAY_ROW rows[OVERLAY_ROWS];
    for (u32 i = 0; i < OVERLAY_ROWS; i++) rows[i] = (OVERLAY_ROW){ 0 };
    u32 n = tab->fill(tab->context, rows, MAX_ROWS < OVERLAY_ROWS ? MAX_ROWS : OVERLAY_ROWS);
    if (n > OVERLAY_ROWS) n = OVERLAY_ROWS;
    if (n > MAX_ROWS) n = MAX_ROWS;
    for (u32 i = 0; i < n; i++) {
        r[i].name = rows[i].name ? rows[i].name : "";
        rows[i].value[OVERLAY_VALUE - 1] = 0;
        add(&r[i].value, rows[i].value);
        r[i].hint = rows[i].hint;
        r[i].active = rows[i].active;
    }
    return n;
}

static u32 mods_rows(Row *r, const Screen *screen) { (void)screen; return switch_rows(r, false); }
static u32 patches_rows(Row *r, const Screen *screen) { (void)screen; return switch_rows(r, true); }

static bool has(bool restart)
{
    for (u32 i = 0; i < item_count; i++)
        if ((items[i].when == OVERLAY_RESTART) == restart) return true;
    return false;
}

static const Tab all_tabs[] = {
    { "SYSTEM", system_rows, NULL, OVERLAY_ICON_CONSOLE },
    { "MODS", mods_rows },
    { "PATCHES", patches_rows },
    { "FILES", NULL, &browse_files },
    { "NETWORK", NULL, &browse_network },
    { "POWER", power_rows, NULL, OVERLAY_ICON_POWER },
};

// The tabs shown: MODS and PATCHES only when a plugin put something there;
// plugins' own tabs after them, before FILES; NETWORK only with netiso.
static Tab plugin_tab_entries[OVERLAY_MAX_TABS];
static const Tab *tabs[sizeof all_tabs / sizeof *all_tabs + OVERLAY_MAX_TABS];
static u32 TABS;

static void choose_tabs(void)
{
    TABS = 0;
    for (u32 i = 0; i < sizeof all_tabs / sizeof *all_tabs; i++) {
        if (all_tabs[i].fill == mods_rows && !has(false)) continue;
        if (all_tabs[i].fill == patches_rows && !has(true)) continue;
        if (all_tabs[i].plugin == &browse_network && !browse_network_there()) continue;
        if (all_tabs[i].plugin == &browse_files)
            for (u32 k = 0; k < plugin_tab_count; k++) {
                plugin_tab_entries[k] = (Tab){ plugin_tabs[k]->name, NULL, plugin_tabs[k] };
                tabs[TABS++] = &plugin_tab_entries[k];
            }
        tabs[TABS++] = &all_tabs[i];
    }
}

// --- drawing --------------------------------------------------------------------

// Where paint goes: the screen (CPU), or a triangle sink when sink is set (GPU).
typedef struct Design {
    const Screen *screen;
    float s, x0, y0;  // y0: 0 on screen, -top in a buffer
    TriSink *sink;
    void *sink_context;
} Design;
enum { LEFT, CENTRE, RIGHT };

static float dx(const Design *d, float x) { return d->x0 + x * d->s; }
static float dy(const Design *d, float y) { return d->y0 + y * d->s; }

static void label_xy(const Design *d, Font *font, const char *text, float x, float y, float wide, float size, u32 argb,
                     int align)
{
    float px = size * d->s, pw = wide * d->s, w = align == LEFT ? 0 : text_width(font, text, pw);
    float left = dx(d, x) - (align == CENTRE ? w / 2 : align == RIGHT ? w : 0);
    if (d->sink) text_emit_xy(font, d->sink, d->sink_context, text, left, dy(d, y), pw, px, argb);
    else text_draw_xy(font, d->screen, text, left, dy(d, y), pw, px, argb);
}

static void label(const Design *d, Font *font, const char *text, float x, float y, float size, u32 argb, int align)
{
    float px = size * d->s, w = align == LEFT ? 0 : text_width(font, text, px);
    float left = dx(d, x) - (align == CENTRE ? w / 2 : align == RIGHT ? w : 0);
    if (d->sink) text_emit(font, d->sink, d->sink_context, text, left, dy(d, y), px, argb);
    else text_draw(font, d->screen, text, left, dy(d, y), px, argb);
}

// A saved piece of the painted picture (design rectangle).
typedef struct Saved { u32 x, y, w, h; u8 *pixels; } Saved;

static void save(const Design *d, Saved *saved, float x0, float y0, float x1, float y1)
{
    const Screen *s = d->screen;
    u32 size = s->bpp == 32 ? 4 : 2;
    int a = (int)dx(d, x0), b = (int)dy(d, y0), c = (int)dx(d, x1) + 1, e = (int)dy(d, y1) + 1;
    if (a < 0) a = 0;
    if (b < 0) b = 0;
    if (c > (int)s->width) c = s->width;
    if (e > (int)s->height) e = s->height;
    saved->x = a, saved->y = b, saved->w = c > a ? c - a : 0, saved->h = e > b ? e - b : 0;
    saved->pixels = saved->w && saved->h ? ExAllocatePool(saved->w * saved->h * size) : NULL;
    if (!saved->pixels) return;
    for (u32 row = 0; row < saved->h; row++) {
        const u8 *from = s->bits + (saved->y + row) * s->pitch + saved->x * size;
        u8 *to = saved->pixels + row * saved->w * size;
        for (u32 i = 0; i < saved->w * size; i++) to[i] = from[i];
    }
}

static void forget(Saved *saved)
{
    if (saved->pixels) ExFreePool(saved->pixels);
    saved->pixels = NULL;
}

// The mockup's selection bar: a lime band with a cut top-right corner.
static void bar(const Design *d, float y)
{
    float a[2] = { dx(d, 205), dy(d, y - 38) }, b[2] = { dx(d, 760), dy(d, y - 38) }, c[2] = { dx(d, 775), dy(d, y - 25) };
    float e[2] = { dx(d, 775), dy(d, y + 10) }, f[2] = { dx(d, 205), dy(d, y + 10) };
    if (d->sink) {  // the same outline as triangles: a b c e f
        d->sink(d->sink_context, a, b, f, BAR);
        d->sink(d->sink_context, b, e, f, BAR);
        d->sink(d->sink_context, b, c, e, BAR);
        return;
    }
    screen_rect(d->screen, (u32)a[0], (u32)a[1], (u32)b[0], (u32)f[1], BAR);
    screen_rect(d->screen, (u32)b[0], (u32)c[1], (u32)e[0], (u32)e[1], BAR);
    float corner[2] = { b[0], c[1] };
    screen_triangle(d->screen, b, c, corner, BAR);
}

// The bar's outline for a row that can be selected but is not (GPU view):
// thin lines along a b c e f, as the dash outlines its unselected buttons.
#define OUTLINE 0x90BEF03Cu
static void line(const Design *d, const float *p, const float *q, float width)
{
    float vx = q[0] - p[0], vy = q[1] - p[1], len = r_sqrt(vx * vx + vy * vy);
    if (len <= 0) return;
    float nx = -vy / len * width / 2, ny = vx / len * width / 2;
    float a[2] = { p[0] + nx, p[1] + ny }, b[2] = { q[0] + nx, q[1] + ny };
    float c[2] = { q[0] - nx, q[1] - ny }, e[2] = { p[0] - nx, p[1] - ny };
    d->sink(d->sink_context, a, b, c, OUTLINE);
    d->sink(d->sink_context, a, c, e, OUTLINE);
}

static void outline(const Design *d, float y)
{
    if (!d->sink) return;
    float pts[5][2] = { { dx(d, 205), dy(d, y - 38) }, { dx(d, 760), dy(d, y - 38) }, { dx(d, 775), dy(d, y - 25) },
                        { dx(d, 775), dy(d, y + 10) }, { dx(d, 205), dy(d, y + 10) } };
    float width = 2.5f * d->s;
    for (int i = 0; i < 5; i++) line(d, pts[i], pts[(i + 1) % 5], width);
}

#define REPEAT_AFTER_MS 400
#define REPEAT_MS 60
#define LETTER_REPEAT_MS 150  // left/right through a long list's letters
#define LETTER_MS 900         // the letter stays this long
#define FASTER_MS 1400        // up/down held this long in a rolling list: FASTER rows at a time,
#define FASTEST_MS 3000       // then FASTEST (no more than browse.c's MARGIN)
#define FASTER 3
#define FASTEST 8
#define HOLD_MS 2000  // Black, for a tab's hold

typedef struct Menu {
    Design d;
    Font head, body;
    Saved header, list, hint, jump;
    char letter;  // jumped to with left/right, 0: not shown
    u8 *work;  // the largest area, for flicker-free repaints
    u32 tab, row, count;
    u32 top;    // the first row shown
    u32 slots;  // rows shown at once: the dash's menu buttons (GPU view), else SLOTS flat rows
    float slot[VIEW_SLOTS][4];  // the buttons, design pixels: left, right, centre y, height
    Row rows[MAX_ROWS];
} Menu;

// What the list shows, from m->top; up, down: rows beyond (the chevrons).
typedef struct Window { u32 first, shown; bool up, down; } Window;
static Window window(const Menu *m)
{
    Window w = { m->top, m->count - m->top < m->slots ? m->count - m->top : m->slots, m->top > 0, false };
    w.down = w.first + w.shown < m->count;
    return w;
}

// The selected row in view (scrolled as little as needed).
static void keep_in_view(Menu *m)
{
    if (m->row == NO_ROW) return;
    if (m->row < m->top) m->top = m->row;
    if (m->row >= m->top + m->slots) m->top = m->row - m->slots + 1;
}

// Whether it is: the information rows below or above it can be scrolled to, past it.
static bool in_view(const Menu *m) { return m->row == NO_ROW || (m->row >= m->top && m->row < m->top + m->slots); }

// The tab's rows when it is one of browse.c's (they roll), else NULL.
static const OVERLAY_TAB *rolling(const Menu *m)
{
    const OVERLAY_TAB *tab = tabs[m->tab]->plugin;
    return tab == &browse_files || tab == &browse_network ? tab : NULL;
}

static void fill(Menu *m)
{
    for (u32 i = 0; i < MAX_ROWS; i++) m->rows[i] = (Row){ 0 };
    const Tab *t = tabs[m->tab];
    u32 cursor = rolling(m) ? browse_cursor(rolling(m)) : 0;
    m->count = t->plugin ? plugin_rows(m->rows, t->plugin) : t->fill(m->rows, m->d.screen);
    for (u32 i = 0; i < m->count; i++) m->rows[i].active |= m->rows[i].act || m->rows[i].item;
    // Keep the selection on an active row: the nearest one below, else above.
    if (m->row == NO_ROW && rolling(m) && browse_cursor(rolling(m)) < m->count) m->row = browse_cursor(rolling(m));  // a list that came late
    else if (rolling(m) && browse_cursor(rolling(m)) != cursor) m->row = browse_cursor(rolling(m)), keep_in_view(m);  // rows came above it
    if (!(m->row < m->count && m->rows[m->row].active)) {
        u32 from = m->row < m->count ? m->row : m->count ? m->count - 1 : 0, found = NO_ROW;
        for (u32 i = from; found == NO_ROW && i < m->count; i++)
            if (m->rows[i].active) found = i;
        for (u32 i = from + 1; found == NO_ROW && i-- > 0;)
            if (i < m->count && m->rows[i].active) found = i;
        m->row = found;
        keep_in_view(m);
    }
    // Else the view stays where it was scrolled to, unless the list got shorter.
    u32 last = m->count > m->slots ? m->count - m->slots : 0;
    if (m->top > last) m->top = last;
}

// Another list is shown: from its start, or where its tab wants the cursor.
static void enter_list(Menu *m)
{
    m->row = m->top = 0;
    if (!rolling(m)) return;
    m->row = browse_cursor(rolling(m));
    if (m->row > m->slots / 2) m->top = m->row - m->slots / 2;
}

// The next active row from the selected one, step +1 down or -1 up; the same if none.
static u32 next_row(const Menu *m, int step)
{
    if (m->row == NO_ROW) return NO_ROW;
    for (u32 i = m->row + step; i < m->count; i += step)
        if (m->rows[i].active) return i;
    return m->row;
}

static const Row *selected_row(const Menu *m) { return m->row < m->count ? &m->rows[m->row] : NULL; }

// On the GPU view: the view (the sink's context), else NULL.
static View *gpu_view(const Design *d) { return d->sink == view_sink ? d->sink_context : NULL; }

// A button pod with its letter at a design point (the centre), r in design pixels.
// A pod and its letter, as the dash's: the heading font at 0.605 units in a
// pod 0.49 units round (1.235 radii), its caps (0.573) centred.
static void pod(Menu *m, const Design *d, const char *letter, float x, float y, float r, bool mirror)
{
    float size = 1.235f * r;
    view_pod(gpu_view(d), dx(d, x), dy(d, y), r * d->s, mirror);
    label(d, &m->head, letter, x, y + size * 0.573f / 2, size, ROW_TEXT, CENTRE);
}

static void paint_header(Menu *m, const Design *d)
{
    View *view = gpu_view(d);
    bool dash = view && m->slot[0][1] > m->slot[0][0];
    // LT/RT: there, in the dash's text colour, so they don't stand out
    label(d, &m->head, "LT", 148, dash ? 168 : 190, 28, dash ? ROW_TEXT : TEXT, CENTRE);
    label(d, &m->head, "RT", 836, dash ? 200 : 222, 28, dash ? ROW_TEXT : TEXT, CENTRE);
    if (!dash) {  // the next tabs' names: no room beside the dash's header
        label(d, &m->head, tabs[(m->tab + TABS - 1) % TABS]->name, 283, 160, 20, DIM, CENTRE);
        label(d, &m->head, tabs[(m->tab + 1) % TABS]->name, 733, 170, 20, DIM, CENTRE);
    }
    if (dash) {
        // As the dash's "SETTINGS": the heading font at 1.3 units, 0.7 left
        // of the list's text and 2.233 above its first baseline, on the
        // buttons' plane (in the first button's box; 1.26 units its height).
        const float *s = m->slot[0];
        float unit = s[3] / 1.26f;
        view_onto(view, 0);
        label(d, &m->head, tabs[m->tab]->name, s[0] + s[3] * 0.45f - 0.7f * unit,
              s[2] + 0.2f * s[3] - 2.233f * unit + 4 / d->s,  // 4 pixels lower: the user's eye
              1.3f * unit, ROW_TEXT, LEFT);
        view_onto(view, -1);
        return;
    }
    label(d, &m->head, tabs[m->tab]->name, 488, 158, 48, LIME, CENTRE);
}

// The dash's "more this way" chevron, at the right end of an end row.
#define CHEVRON_X 748
static void chevron(const Design *d, float x, float mid, bool up)
{
    float h = up ? -7 : 7, w = 11, t = 4.5f;  // a V (or A): two thick strokes
    for (int side = -1; side <= 1; side += 2) {
        float outer[2] = { dx(d, x + side * w), dy(d, mid - h) }, tip[2] = { dx(d, x), dy(d, mid + h) };
        float tip2[2] = { dx(d, x), dy(d, mid + h - (up ? -t : t) * 1.6f) };
        float outer2[2] = { dx(d, x + side * (w - t)), dy(d, mid - h) };
        if (d->sink) d->sink(d->sink_context, outer, tip, tip2, LIME), d->sink(d->sink_context, outer, tip2, outer2, LIME);
        else screen_triangle(d->screen, outer, tip, tip2, LIME), screen_triangle(d->screen, outer, tip2, outer2, LIME);
    }
}

static void tri(const Design *d, const float *a, const float *b, const float *c, u32 argb)
{
    if (d->sink) d->sink(d->sink_context, a, b, c, argb);
    else screen_triangle(d->screen, a, b, c, argb);
}

static void box(const Design *d, float x0, float y0, float x1, float y1, u32 argb)
{
    float a[2] = { dx(d, x0), dy(d, y0) }, b[2] = { dx(d, x1), dy(d, y0) };
    float c[2] = { dx(d, x1), dy(d, y1) }, e[2] = { dx(d, x0), dy(d, y1) };
    tri(d, a, b, c, argb), tri(d, a, c, e, argb);
}

// A ring (inner 0: a disc) at design (x, y), radii in design pixels.
static void ring(const Design *d, float x, float y, float outer, float inner, u32 argb)
{
    const int N = 24;
    for (int i = 0; i < N; i++) {
        float a0 = 6.2831853f * i / N, a1 = 6.2831853f * (i + 1) / N;
        float c0 = r_cos(a0), s0 = r_sin(a0), c1 = r_cos(a1), s1 = r_sin(a1);
        float p0[2] = { dx(d, x + c0 * outer), dy(d, y + s0 * outer) }, p1[2] = { dx(d, x + c1 * outer), dy(d, y + s1 * outer) };
        float q0[2] = { dx(d, x + c0 * inner), dy(d, y + s0 * inner) }, q1[2] = { dx(d, x + c1 * inner), dy(d, y + s1 * inner) };
        tri(d, p0, p1, q1, argb);
        if (inner > 0) tri(d, p0, q1, q0, argb);
    }
}

// The marks of a pinned and a recent game, their right edge at x, as wide as MARK of the text's size.
#define MARK 0.72f
static void star(const Design *d, float x, float y, float r, u32 argb)
{
    float centre[2] = { dx(d, x), dy(d, y) }, before[2] = { dx(d, x), dy(d, y - r) };
    for (int i = 1; i <= 10; i++) {
        float a = 6.2831853f * i / 10, q = i & 1 ? r * 0.42f : r;
        float p[2] = { dx(d, x + r_sin(a) * q), dy(d, y - r_cos(a) * q) };
        tri(d, centre, before, p, argb);
        before[0] = p[0], before[1] = p[1];
    }
}

static void clock(const Design *d, float x, float y, float r, u32 argb)
{
    float w = r * 0.2f;
    ring(d, x, y, r, r - w, argb);
    box(d, x - w / 2, y - r * 0.6f, x + w / 2, y + w / 2, argb);
    box(d, x + w / 2, y - w / 2, x + r * 0.5f, y + w / 2, argb);
}

static bool mark(const Design *d, const char *s, float x, float base, float size, u32 argb, bool draw)
{
    bool pinned = same(s, "[STAR]");
    if (!pinned && !same(s, "[CLOCK]")) return false;
    float r = MARK / 2 * size, y = base - 0.303f * size;  // centred on the caps
    if (!draw) return true;
    if (pinned) star(d, x - r, y, r, argb);
    else clock(d, x - r, y, r * 0.85f, argb);
    return true;
}

/* A battery as phones drew it around 2001: a thick outline, the contact at
 * its end and up to four bars, or a bolt while it charges. Its right edge at
 * x, as tall as the text's caps (0.606 of size) on the baseline; its width. */
#define BATTERY_LOW 0xFFE0402Cu  // the bar at 20 % and less
static float battery(const Design *d, u32 percent, bool charging, float x, float base, float size, u32 argb)
{
    float h = 0.6f * size, line = 0.065f * size, gap = 0.05f * size, nub = 0.085f * size, w = 1.16f * size;
    float x1 = x - nub, x0 = x1 - w, y0 = base - h;
    box(d, x0, y0, x1, y0 + line, argb), box(d, x0, base - line, x1, base, argb);
    box(d, x0, y0 + line, x0 + line, base - line, argb), box(d, x1 - line, y0 + line, x1, base - line, argb);
    box(d, x1, y0 + 0.28f * h, x, base - 0.28f * h, argb);
    float left = x0 + line + gap, right = x1 - line - gap, top = y0 + line + gap, bottom = base - line - gap;
    if (charging) {  // two slim triangles, overlapping in the middle
        float cx = (left + right) / 2, cy = (top + bottom) / 2, bw = 0.3f * size, bh = bottom - top;
        float a[2] = { dx(d, cx + bw * 0.35f), dy(d, top) }, b[2] = { dx(d, cx - bw), dy(d, cy + bh * 0.1f) };
        float c[2] = { dx(d, cx + bw * 0.25f), dy(d, cy + bh * 0.1f) }, e[2] = { dx(d, cx - bw * 0.35f), dy(d, bottom) };
        float f[2] = { dx(d, cx + bw), dy(d, cy - bh * 0.1f) }, g[2] = { dx(d, cx - bw * 0.25f), dy(d, cy - bh * 0.1f) };
        tri(d, a, b, c, argb), tri(d, e, f, g, argb);
    } else {
        u32 bars = percent > 75 ? 4 : percent > 50 ? 3 : percent > 25 ? 2 : percent ? 1 : 0;
        float each = (right - left - 3 * gap) / 4;
        for (u32 i = 0; i < bars; i++)
            box(d, left + i * (each + gap), top, left + i * (each + gap) + each, bottom, percent <= 20 ? BATTERY_LOW : argb);
    }
    return w + nub;
}

// A colour's swatch, framed; placed as the battery is.
static void swatch(const Design *d, u32 colour, float x, float base, float size, u32 argb)
{
    float h = 0.6f * size, line = 0.065f * size, x0 = x - 1.16f * size, y0 = base - h;
    box(d, x0, y0, x, base, argb);
    box(d, x0 + line, y0 + line, x - line, base - line, 0xFF000000u | colour);
}

// The colour in "[COLOR RRGGBB]" at s, or -1.
static int colour_tag(const char *s)
{
    static const char tag[] = "[COLOR ";
    u32 n = 0;
    int colour = 0;
    while (tag[n] && s[n] == tag[n]) n++;
    if (tag[n]) return -1;
    for (u32 end = n + 6; n < end; n++) {
        char c = s[n];
        if (c >= '0' && c <= '9') colour = colour << 4 | (c - '0');
        else if (c >= 'A' && c <= 'F') colour = colour << 4 | (c - 'A' + 10);
        else return -1;
    }
    return s[n] == ']' ? colour : -1;
}
#define COLOUR_TAG 14  // its length

// A row's value, its right end at x: the text, and the battery or swatch its tag asks for (api.h).
// Text that would run into the row's name (from left on) is squeezed to fit.
static void row_value(Menu *m, const Design *d, const char *name, float left, const char *s, float x, float base, float size,
                      u32 argb)
{
    static const char *const tags[2] = { "[BATTERY ", "[CHARGING " };
    if (mark(d, s, x, base, size, argb, true)) return;
    int colour = colour_tag(s);
    if (colour >= 0) {
        s += COLOUR_TAG;
        label(d, &m->body, s, x, base, size, argb, RIGHT);
        swatch(d, (u32)colour, x - text_width(&m->body, s, size * d->s) / d->s - (*s ? 0.3f * size : 0), base, size, argb);
        return;
    }
    for (u32 t = 0; t < 2; t++) {
        u32 n = 0, percent = 0;
        while (tags[t][n] && s[n] == tags[t][n]) n++;
        if (tags[t][n]) continue;
        while (s[n] >= '0' && s[n] <= '9' && percent <= 100) percent = percent * 10 + (u32)(s[n++] - '0');
        if (s[n] != ']') break;
        s += n + 1;
        label(d, &m->body, s, x, base, size, argb, RIGHT);
        battery(d, percent, t == 1, x - text_width(&m->body, s, size * d->s) / d->s - (*s ? 0.3f * size : 0), base, size, argb);
        return;
    }
    float room = x - left - text_width(&m->body, name, size * d->s) / d->s - 0.4f * size;
    float width = text_width(&m->body, s, size * d->s) / d->s;
    if (width > room && room > 0) label_xy(d, &m->body, s, x, base, size * room / width, size, argb, RIGHT);
    else label(d, &m->body, s, x, base, size, argb, RIGHT);
}

// A row's name, from left on: one too long for its row (right: the value's
// end) is squeezed to SQUEEZE at most, then cut.
#define SQUEEZE 0.8f
static void row_name(Menu *m, const Design *d, const char *name, float left, const char *value, float right, float base,
                     float size, u32 argb)
{
    float taken = *value ? text_width(&m->body, value, size * d->s) / d->s : 0;
    if (mark(d, value, 0, 0, size, 0, false)) taken = MARK * size;
    if (taken > 3 * size) taken = 3 * size;  // a longer one is squeezed itself (row_value)
    float room = right - left - taken - (*value ? 0.4f * size : 0), width = text_width(&m->body, name, size * d->s) / d->s;
    if (width <= room || room <= 0) {
        label(d, &m->body, name, left, base, size, argb, LEFT);
        return;
    }
    char cut[80];
    u32 n = 0;
    while (name[n] && n < sizeof cut - 4) cut[n] = name[n], n++;
    cut[n] = 0;
    while (width * SQUEEZE > room && n > 1) {
        n--;
        while (n > 1 && cut[n - 1] == ' ') n--;
        cut[n] = cut[n + 1] = cut[n + 2] = '.', cut[n + 3] = 0;
        width = text_width(&m->body, cut, size * d->s) / d->s;
    }
    label_xy(d, &m->body, cut, left, base, width > room ? size * room / width : size, size, argb, LEFT);
}

static void paint_list(Menu *m, const Design *d)
{
    Window w = window(m);
    bool dash = gpu_view(d) && m->slot[0][1] > m->slot[0][0];  // on the dash's menu buttons
    for (u32 k = 0, i = w.first; i < w.first + w.shown; i++, k++) {
        bool selected = i == m->row, active = m->rows[i].active;
        bool more = (i == w.first && w.up) || (i + 1 == w.first + w.shown && w.down);
        u32 text = selected ? ON_BAR : ROW_TEXT;
        if (dash) {
            // a button only where A or left/right does something; information rows are plain text
            const float *s = m->slot[k];
            // as the dash's: XBox Book at scale 1 on a button 1.26 units tall
            // (caps 0.48 of it), the baseline 0.7 down (measured on UIX)
            float size = s[3] / 1.26f, base = s[2] + 0.2f * s[3];  // in its box: the face mapping does the perspective
            if (active) view_slot(gpu_view(d), k, selected);
            view_onto(gpu_view(d), (int)k);  // the text lies on its button, as the dash's 3D text
            float right = s[1] - s[3] * 0.55f;
            if (more) chevron(d, right, s[2], i == w.first && w.up), right -= s[3] * 0.6f;
            row_name(m, d, m->rows[i].name, s[0] + s[3] * 0.45f, m->rows[i].value.s, right, base, size, text);
            row_value(m, d, m->rows[i].name, s[0] + s[3] * 0.45f, m->rows[i].value.s, right, base, size, text);
            view_onto(gpu_view(d), -1);
            continue;
        }
        float y = 300 + 56 * k;
        if (selected) bar(d, y);
        else if (active) outline(d, y);
        float right = more ? CHEVRON_X - 22 : 755;
        row_name(m, d, m->rows[i].name, 220, m->rows[i].value.s, right, y + 2, 38, text);
        row_value(m, d, m->rows[i].name, 220, m->rows[i].value.s, right, y + 2, 38,
                  selected ? ON_BAR : LIME);
        if (more) chevron(d, CHEVRON_X, y - 14, i == w.first && w.up);
    }
}

// --- the hint: up to two lines, with button icons --------------------------------

// Buttons in a hint, as tokens: [A] [B] [X] [Y] [BLACK] [WHITE]. Drawn in
// the dash's lime (small pods), or the pad's colours with
// OVERLAY_COLOR_BUTTONS = True (the users' poll chose lime).
typedef struct ButtonIcon { const char *name; u32 colored, letter; } ButtonIcon;
static const ButtonIcon button_icons[] = {
    { "A", 0xFF3CA82Cu, 0xFFFFFFFFu },     { "B", 0xFFD42A1Eu, 0xFFFFFFFFu },     { "X", 0xFF2A64D2u, 0xFFFFFFFFu },
    { "Y", 0xFFE8C81Cu, 0xFF282800u },     { "BLACK", 0xFF1A1A1Au, 0 },           { "WHITE", 0xFFE8E8E8u, 0 },
};
#define BUTTON_ICONS (sizeof button_icons / sizeof *button_icons)

// A token at s: its icon (and style, length), or -1.
static int button_token(const char *s, bool *dash, u32 *length)
{
    if (*s != '[') return -1;
    char close = ']';
    for (u32 i = 0; i < BUTTON_ICONS; i++) {
        const char *n = button_icons[i].name;
        u32 k = 0;
        while (n[k] && s[1 + k] == n[k]) k++;
        if (!n[k] && s[1 + k] == close) {
            *dash = !color_buttons, *length = k + 2;
            return (int)i;
        }
    }
    return -1;
}

// One button icon with its left edge at x, on the line's baseline; its width.
static float button_icon(Menu *m, const Design *d, int i, bool dash, float x, float base, float size, bool draw)
{
    float r = 0.42f * size, cy = base - 0.303f * size;  // round, centred on the caps
    if (!draw) return 2 * r;
    const ButtonIcon *b = &button_icons[i];
    bool black = b->letter == 0 && b->colored < 0xFF808080u;
    u32 fill = dash ? (black ? ON_BAR : ROW_TEXT) : b->colored;
    ring(d, x + r, cy, r, 0, fill);
    if (black) ring(d, x + r, cy, r, r * 0.8f, dash ? ROW_TEXT : 0xFF808080u);  // its rim, to be seen
    if (b->letter) {
        float ls = 0.95f * size;
        label(d, &m->head, b->name, x + r, cy + ls * 0.573f / 2, ls, dash ? ON_BAR : b->letter, CENTRE);
    }
    return 2 * r;
}

// A piece of hint text (no newline) measured, or drawn from x: words and icons.
static float hint_run(Menu *m, const Design *d, const char *s, u32 n, float x, float base, float size, u32 argb, bool draw)
{
    char text[96];
    u32 t = 0;
    float w = 0;
    for (u32 i = 0; i <= n; i++) {
        bool dash;
        u32 length = 0;
        int icon = i < n ? button_token(s + i, &dash, &length) : -1;
        if (i == n || icon >= 0) {  // the text so far
            text[t] = 0;
            if (t) {
                if (draw) label(d, &m->body, text, x + w, base, size, argb, LEFT);
                w += text_width(&m->body, text, size * d->s) / d->s;
            }
            t = 0;
            if (icon >= 0) w += button_icon(m, d, icon, dash, x + w, base, size, draw), i += length - 1;
        } else if (t < sizeof text - 1) {
            text[t++] = s[i];
        }
    }
    return w;
}

// The hint, its caps' middle at (x, y) (the panel's middle), on up to two lines: newlines break, long lines
// wrap at spaces, or anywhere in a word that fills a line; past two lines it is cut.
#define HINT_SIZE 31
#define HINT_WIDTH 400
static void hint_text(Menu *m, const Design *d, const char *hint, float x, float y, u32 argb)
{
    const char *start[2];
    u32 length[2], lines = 0;
    const char *s = hint;
    while (*s && lines < 2) {
        u32 end = 0, fit = 0;
        while (s[end] && s[end] != '\n') {
            end++;
            if (!s[end] || s[end] == ' ' || s[end] == '\n') {
                if (hint_run(m, d, s, end, 0, 0, HINT_SIZE, argb, false) > HINT_WIDTH && fit) break;
                fit = end;
            }
        }
        if (!fit) fit = end;
        while (fit > 1 && hint_run(m, d, s, fit, 0, 0, HINT_SIZE, argb, false) > HINT_WIDTH) fit--;
        start[lines] = s, length[lines] = fit, lines++;
        s += fit;
        while (*s == ' ' || *s == '\n') s++;
    }
    float lead = HINT_SIZE * 1.1f;  // baseline to baseline
    for (u32 l = 0; l < lines; l++) {
        float w = hint_run(m, d, start[l], length[l], 0, 0, HINT_SIZE, argb, false);
        float base = y + 0.303f * HINT_SIZE + (l - (lines - 1) / 2.0f) * lead;  // caps 0.606 high
        hint_run(m, d, start[l], length[l], x - w / 2, base, HINT_SIZE, argb, true);
    }
}

static void paint_hint(Menu *m, const Design *d)
{
    float pods[2][3];
    View *view = gpu_view(d);
    if (view && view_buttons(view, pods)) {
        // the frame's pods: their letters, and what they do beside them (design pixels)
        float bx = (pods[0][0] - d->x0) / d->s, by = (pods[0][1] - d->y0) / d->s, br = pods[0][2] / d->s;
        float ax = (pods[1][0] - d->x0) / d->s, ay = (pods[1][1] - d->y0) / d->s, ar = pods[1][2] / d->s;
        pod(m, d, "B", bx, by, br, false);
        pod(m, d, "A", ax, ay, ar, true);  // the dash's pods lean apart
        // what they do, beside and a little under them: the dash's places
        // and its squeezed body text (0.375 x 0.475 units by a 0.49 pod)
        label_xy(d, &m->body, "BACK", bx - 1.508f * br, by + 0.882f * br, 0.765f * br, 0.969f * br, XBOX_GREEN, RIGHT);
        label_xy(d, &m->body, "SELECT", ax + 1.363f * ar, ay + 0.847f * ar, 0.765f * ar, 0.969f * ar, XBOX_GREEN, LEFT);
        if (selected_row(m) && selected_row(m)->hint) {
            // as the dash's panel text: on the buttons' plane, NavType (smaller than its 1 unit, to fit)
            bool plane = m->slot[0][1] > m->slot[0][0];
            if (plane) view_onto_at(view, 0, dx(d, 892), dy(d, 745));
            hint_text(m, d, selected_row(m)->hint, 892, 729, plane ? ROW_TEXT : TEXT);  // the panel's middle (measured)
            if (plane) view_onto(view, -1);
        }
        return;
    }
    const char *hint = selected_row(m) && selected_row(m)->hint ? selected_row(m)->hint : "[B] back to the game";
    hint_text(m, d, hint, 892, 737, TEXT);
}

// The letter jumped to, large beside the list.
#define LETTER_X 985
#define LETTER_Y 435
#define LETTER_R 92
static void paint_letter(Menu *m, const Design *d)
{
    if (!m->letter) return;
    float size = LETTER_R * 1.5f;
    ring(d, LETTER_X, LETTER_Y, LETTER_R, 0, 0xE0032C00u);
    ring(d, LETTER_X, LETTER_Y, LETTER_R, LETTER_R - 6, LIME);
    char text[2] = { m->letter, 0 };
    if (m->letter == '*') star(d, LETTER_X, LETTER_Y, LETTER_R * 0.6f, LIME);
    else label(d, m->letter == '#' ? &m->body : &m->head, text, LETTER_X, LETTER_Y + size * 0.573f / 2, size, LIME, CENTRE);
}

/* Repaints one saved area without flicker: its saved background goes into
 * the work buffer, paint() draws there, and the finished area is copied to
 * the screen in one pass. */
static void repaint(Menu *m, const Saved *area, void (*paint)(Menu *, const Design *))
{
    const Screen *s = m->d.screen;
    u32 size = s->bpp == 32 ? 4 : 2, bytes = area->w * area->h * size;
    if (!area->pixels || !m->work) return;
    for (u32 i = 0; i < bytes; i++) m->work[i] = area->pixels[i];
    Screen off = { m->work, area->w * size, area->w, area->h, s->bpp };
    Design d = m->d;
    d.screen = &off, d.x0 -= area->x, d.y0 -= area->y;
    paint(m, &d);
    for (u32 row = 0; row < area->h; row++) {
        const u8 *from = m->work + row * area->w * size;
        u8 *to = s->bits + (area->y + row) * s->pitch + area->x * size;
        for (u32 i = 0; i < area->w * size; i++) to[i] = from[i];
    }
}

static bool same_rows(const Row *a, const Row *b, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        if (a[i].name != b[i].name && !same(a[i].name, b[i].name)) return false;
        if (a[i].active != b[i].active) return false;
        for (u32 k = 0; k < VALUE; k++) {
            if (a[i].value.s[k] != b[i].value.s[k]) return false;
            if (!a[i].value.s[k]) break;
        }
    }
    return true;
}

static u32 now_ms(void) { return KeTickCount; }
#define FADE_MS 300  // the dash's camera flights take a second: shorter, not to keep anyone waiting

static volatile bool close_asked;
void menu_close(void) { close_asked = true; }

bool menu_run(const USBPAD *usb, const Screen *screen, bool may_give_up)
{
    static u32 last_tab;  // where it was left, for the next open
    Menu *m = ExAllocatePool(sizeof(Menu));
    if (!m) return true;
    close_asked = false;
    *m = (Menu){ 0 };
    u32 started = now_ms();
    m->d = (Design){ screen, screen->height / 960.0f, 0 };
    m->d.x0 = (screen->width - 1280 * m->d.s) / 2;
    choose_tabs();
    m->tab = last_tab < TABS ? last_tab : 0;

    const GPU *gpu = gpu_mode ? gpu_find() : NULL;
    View *view = gpu && sse_enabled() ? view_open(gpu, screen) : NULL;  // dims its copy of the picture
    if (!view && gpu && sse_enabled() && may_give_up) {
        ExFreePool(m);
        return false;
    }
    if (view) view_noisy(view, noisy_camera);
    else screen_dim(screen, 0, 0, screen->width, screen->height);
    m->slots = SLOTS;
    float px[VIEW_SLOTS][4];
    u32 buttons = view ? view_slots(view, px) : 0;
    for (u32 i = 0; i < buttons; i++) {  // screen to design pixels
        m->slot[i][0] = (px[i][0] - m->d.x0) / m->d.s, m->slot[i][1] = (px[i][1] - m->d.x0) / m->d.s;
        m->slot[i][2] = (px[i][2] - m->d.y0) / m->d.s, m->slot[i][3] = px[i][3] / m->d.s;
    }
    if (buttons) m->slots = buttons;
    enter_list(m);
    if (!view && !backdrop_draw(screen)) note("no backdrop");
    bool fonts = font_open(&m->head, FONT_HEAD) && font_open(&m->body, FONT_BODY);
    if (fonts && view) {
        font_cache(&m->head), font_cache(&m->body);
        fill(m);
    } else if (fonts) {
        save(&m->d, &m->header, 100, 110, 880, 240);
        save(&m->d, &m->list, 195, 255, 790, 300 + 56 * SLOTS - 30);
        save(&m->d, &m->hint, 690, 695, 1095, 780);  // two lines of the hint
        save(&m->d, &m->jump, LETTER_X - LETTER_R - 2, LETTER_Y - LETTER_R - 2, LETTER_X + LETTER_R + 2, LETTER_Y + LETTER_R + 2);
        u32 size = screen->bpp == 32 ? 4 : 2, most = m->list.w * m->list.h;
        if (m->header.w * m->header.h > most) most = m->header.w * m->header.h;
        m->work = ExAllocatePool(most * size);
        fill(m);
        repaint(m, &m->header, paint_header);
        repaint(m, &m->list, paint_list);
        repaint(m, &m->hint, paint_hint);
        screen_flush();
    } else {
        note("cannot read the dash fonts");
    }

    Buttons last = pad_buttons(usb);  // the opening buttons count as held
    u32 opened = now_ms(), open_seen = opened;
    bool painted = false;  // the menu's layer holds the menu as it is
    const char *painted_hint = NULL;  // the hint in the layer, and the row it was for
    u32 painted_row = ~0u;
    bool header_due = false, list_due = false;  // a paint that failed: again next frame
    u32 refreshed = now_ms();
    u32 tick = now_ms();
    // Opening and closing (GPU view): the menu comes in over FADE_MS from
    // its first frame, and goes back out the same way after B.
    u32 shown_at = 0, closing_at = 0;
    float in = 0, closing_from = 0;
    bool closing = false, stuck = false;
    u32 out_frames = 0;
    u32 repeat_at = now_ms() + REPEAT_AFTER_MS;  // left/right held
    u32 move_at = repeat_at;                     // up/down held
    u32 held_from = 0;                           // since when
    u32 letter_at = 0;      // jumped to the letter shown
    char painted_letter = 0;
    u32 black_at = 0;  // when Black went down on this row
    bool black_armed = false;
    for (;;) {
        // CPU paint: poll every POLL_MS. GPU view: a frame every FRAME_MS at
        // most, sleeping only what is left of it after drawing.
        // (The view also waits for a vertical blank before each frame shows.)
        u32 spent = now_ms() - tick, wait = view ? (spent < FRAME_MS ? FRAME_MS - spent : 0) : POLL_MS;
        if (wait) {
            LARGE_INTEGER interval = { .QuadPart = -(LONGLONG)wait * 10000 };
            KeDelayExecutionThread(KernelMode, FALSE, &interval);
        }
        tick = now_ms();
        Buttons b = pad_buttons(usb);
        bool header = false, list = false;
        // The buttons that opened the menu close it, from any folder; let go
        // for a while first (a held combo can flicker, overlay.c).
        bool leave = close_asked || (b.open && now_ms() - open_seen > OPEN_GAP_MS);
        if (b.open) open_seen = now_ms();
        if (!leave && b.b && !last.b && !closing && fonts && rolling(m) && browse_back(rolling(m))) {
            if (browse_cursor(rolling(m)) != m->row) enter_list(m);
            list = true;
        } else if ((leave || (b.b && !last.b)) && !closing) {
            if (!view || !shown_at || !view_fade(view, in)) break;
            closing = true, closing_at = now_ms(), closing_from = in;
        }
        if (fonts && !closing) {
            if (b.rt && !last.rt) m->tab = (m->tab + 1) % TABS, enter_list(m), header = list = true;
            if (b.lt && !last.lt) m->tab = (m->tab + TABS - 1) % TABS, enter_list(m), header = list = true;
            int move = b.down && !last.down ? 1 : b.up && !last.up ? -1 : 0;
            if (move) move_at = now_ms() + REPEAT_AFTER_MS, held_from = now_ms();
            else if (b.down != b.up && (int)(now_ms() - move_at) >= 0 && (b.down ? last.down : last.up))
                move = b.down ? 1 : -1, move_at = now_ms() + REPEAT_MS;
            u32 held = now_ms() - held_from;
            if (move && rolling(m) && m->row < m->count && held >= FASTER_MS) {
                int to = (int)m->row + move * (held >= FASTEST_MS ? FASTEST : FASTER), end = (int)m->count - 1;
                m->row = to < 0 ? 0 : to > end ? end : to;
                keep_in_view(m), list = true, move = 0;
            }
            if (move > 0) {
                if (!in_view(m) && m->row > m->top) m->top++, list = true;  // back towards it
                else if (next_row(m, 1) != m->row) m->row = next_row(m, 1), keep_in_view(m), list = true;
                else if (window(m).down) m->top++, list = true;  // nothing to select below: scroll
            }
            if (move < 0) {
                if (!in_view(m) && m->row < m->top) m->top--, list = true;
                else if (next_row(m, -1) != m->row) m->row = next_row(m, -1), keep_in_view(m), list = true;
                else if (m->top > 0) m->top--, list = true;
            }
            const OVERLAY_TAB *plugin = tabs[m->tab]->plugin;
            if (b.black && !last.black) black_at = now_ms(), black_armed = true;
            if (!b.black || header || list) black_armed = false;  // let go, or moved to another row
            if (black_armed && now_ms() - black_at >= HOLD_MS) {
                black_armed = false;
                if (plugin && plugin->hold && selected_row(m) && in_view(m)) plugin->hold(plugin->context, m->row), list = true;
            }
            int step = b.right && !last.right ? 1 : b.left && !last.left ? -1 : 0;
            // held: repeats after REPEAT_AFTER_MS, every REPEAT_MS
            if (step) repeat_at = now_ms() + REPEAT_AFTER_MS;
            else if (b.right != b.left && (int)(now_ms() - repeat_at) >= 0 && (b.right ? last.right : last.left))
                step = b.right ? 1 : -1, repeat_at = now_ms() + REPEAT_MS;
            bool a = b.a && !last.a;
            if ((step || a) && !in_view(m)) keep_in_view(m), list = true, step = 0, a = false;  // shown first, then changed
            if (step && rolling(m) && selected_row(m) && browse_long(rolling(m), m->slots)) {
                char letter = browse_letter(rolling(m), step);
                if (letter) m->letter = letter, letter_at = now_ms();
                m->row = m->top = browse_cursor(rolling(m));  // its first entry on top
                repeat_at += LETTER_REPEAT_MS - REPEAT_MS;
                list = true;
            } else if (step && rolling(m) && selected_row(m)) {  // a page
                int to = (int)m->row + step * (int)m->slots, end = (int)m->count - 1;
                m->row = to < 0 ? 0 : to > end ? end : to;
                keep_in_view(m), list = true;
            } else if (step && selected_row(m) && plugin && plugin->adjust) {
                plugin->adjust(plugin->context, m->row, step);
                list = true;
            }
            if (b.x && !last.x && rolling(m) && selected_row(m)) {
                u32 slot = m->row - m->top;
                if (in_view(m) && browse_pin(rolling(m), m->row)) {
                    m->row = browse_cursor(rolling(m));
                    m->top = m->row > slot ? m->row - slot : 0;  // the cursor stays where it is on screen
                    list = true;
                }
            }
            if (m->letter && (header || now_ms() - letter_at >= LETTER_MS)) m->letter = 0;
            if (a && selected_row(m)) {
                const Row *row = selected_row(m);
                if (plugin) {
                    if (plugin->press) plugin->press(plugin->context, m->row), list = true;
                    if (rolling(m) && browse_cursor(plugin) != m->row) enter_list(m);
                } else if (row->item) {
                    bool on = !row->item->get(row->item->context);
                    row->item->set(row->item->context, on);
                    note("%s %s", row->name, on ? "on" : "off");
                    list = true;
                } else if (row->act) {
                    note("action: %s", row->name);
                    row->act();
                }
            }
            if (launch_leaving()) break;
            if (smart_poll()) refreshed = now_ms() - REFRESH_MS;  // shown at once
            if (list && rolling(m)) {
                int moved = browse_move(rolling(m), m->row);
                if (moved) m->row += moved, m->top += moved;
                painted_row = ~0u;  // the hint too: another text at the same place
            }
            if (list) fill(m), refreshed = now_ms();
            if (!list && now_ms() - refreshed >= (rolling(m) ? BROWSE_REFRESH_MS : REFRESH_MS)) {  // repaint only if a value changed
                static Row before[MAX_ROWS];  // not on the stack: 32 rows
                u32 count = m->count;
                for (u32 i = 0; i < MAX_ROWS; i++) before[i] = m->rows[i];
                fill(m), refreshed = now_ms();
                list = count != m->count || !same_rows(before, m->rows, count);
                if (list) painted_row = ~0u;  // with the hint
            }
            if (!view && header) repaint(m, &m->header, paint_header);
            if (!view && list) repaint(m, &m->list, paint_list), repaint(m, &m->hint, paint_hint);
            bool jump = !view && m->letter != painted_letter;
            if (jump) repaint(m, &m->jump, paint_letter), painted_letter = m->letter;
            if (!view && (header || list || jump)) screen_flush();
        }
        if (view) {
            Design d = m->d;
            d.sink = view_sink, d.sink_context = view;
            const OVERLAY_TAB *pt = tabs[m->tab]->plugin;
            u32 icon = pt ? pt->icon : tabs[m->tab]->icon;
            view_icon(view, icon, icon == OVERLAY_ICON_CUSTOM ? overlay_icon(pt->custom) : NULL, pt ? pt->icon_speed : 0);
            // The menu into its supersampled layer when it changed (the dash's
            // look), else painted straight into every frame.
            // Each part alone when it changed: the hint (with the pods) only
            // when the selected row or its hint did.
            bool layered = false;
            const char *hint_now = selected_row(m) ? selected_row(m)->hint : NULL;
            bool hint = !painted || header || hint_now != painted_hint || m->row != painted_row;
            header |= header_due, list |= list_due;
            u32 paint_start = now_ms();
            bool jump = m->letter != painted_letter;
            if (fonts && (header || list || hint || jump) && view_menu_begin(view)) {
                if (!painted || header) view_menu_part(view, 0), paint_header(m, &d);
                if (!painted || header || list) view_menu_part(view, 1), paint_list(m, &d);
                if (hint) view_menu_part(view, 2), paint_hint(m, &d);
                if (jump || !painted) view_menu_part(view, 3), paint_letter(m, &d);
                bool shown = view_menu_end(view);
                if (!painted) note("first menu paint %u ms; %u ms from the menu's start", now_ms() - paint_start, now_ms() - started);
                painted = layered = shown;
                painted_hint = hint_now, painted_row = m->row, painted_letter = m->letter;
                header_due = list_due = false;
                if (!shown) note("menu paint failed, again");
            } else if (painted && (header || list)) {
                if (!list_due && !header_due) note("no menu paint now, again");
                header_due = header, list_due = list;
            }
            layered |= painted;
            if (!shown_at) shown_at = now_ms();
            in = closing ? closing_from - (float)(now_ms() - closing_at) / FADE_MS : (float)(now_ms() - shown_at) / FADE_MS;
            in = in < 0 ? 0 : in > 1 ? 1 : in;
            view_fade(view, in);
            if (view_begin(view, (now_ms() - opened) / 1000.0f)) {
                if (fonts && !layered) paint_header(m, &d), paint_list(m, &d), paint_hint(m, &d), paint_letter(m, &d);
                view_end(view);
            }
            stuck = may_give_up && view_stuck(view) && !closing;
            if (stuck) break;
            // Out: twice, so both buffers hold the title's picture (the
            // title's own is shown on leaving, whichever was drawn last).
            if (closing && in <= 0 && ++out_frames >= 2) break;
        }
        last = b;
    }
    // B is let go before the title runs again, so it never sees it.
    while (!stuck && pad_buttons(usb).any && !launch_leaving()) {
        LARGE_INTEGER interval = { .QuadPart = -(LONGLONG)POLL_MS * 10000 };
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
    browse_end();
    view_close(view);
    last_tab = m->tab;
    forget(&m->header), forget(&m->list), forget(&m->hint), forget(&m->jump);
    if (m->work) ExFreePool(m->work);
    font_close(&m->head), font_close(&m->body);
    ExFreePool(m);
    return !stuck;
}
