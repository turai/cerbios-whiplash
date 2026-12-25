// overlaydemo.dll: how a plugin adds a tab and an animated icon to the
// overlay (overlay/api.h, version 4). A test and an example, not for daily
// use: copy it to the Plugins folder only to try the API.
//
// The DEMO tab: A counts presses, D-pad left/right on "Spin speed" sets how
// fast the icon turns (the cube's own code, and icon_speed for the built-in
// ones), A on "Icon" steps through the built-in icons (orb, console, disc,
// insignia) and its own, "cube": a turning cube drawn with gpu.dll in the
// orb's square (OVERLAY_ICON_CUSTOM).
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#include "../titlehook.h"
#include "../overlay/api.h"
#include "../gpu/api.h"

typedef unsigned int u32;
int _fltused;

static u32 presses, speed = 3;  // speed: 0..9
// What A on "Icon" steps through.
static const struct { unsigned long icon; const char *name; } icons[] = {
    { OVERLAY_ICON_CUSTOM, "cube" },     { OVERLAY_ICON_ORB, "orb" },           { OVERLAY_ICON_CONSOLE, "console" },
    { OVERLAY_ICON_DISC, "disc" },       { OVERLAY_ICON_INSIGNIA, "insignia" }, { OVERLAY_ICON_NETWORK, "network" },
};
static u32 icon;  // into icons
static u32 loaded_ms;

// --- the tab ---------------------------------------------------------------------

static void number(char *out, u32 v)
{
    char digits[10];
    int n = 0;
    do digits[n++] = (char)('0' + v % 10), v /= 10; while (v);
    while (n) *out++ = digits[--n];
    *out = 0;
}

static void text(char *out, const char *s)
{
    while ((*out++ = *s++)) {}
}

static OVERLAY_TAB tab;

static unsigned long fill(void *context, OVERLAY_ROW *rows, unsigned long max)
{
    (void)context;
    if (max < 4) return 0;  // OVERLAY_ROWS is more
    rows[0].name = "Presses", number(rows[0].value, presses), rows[0].hint = "[A] count one more", rows[0].active = true;
    rows[1].name = "Spin speed", number(rows[1].value, speed), rows[1].hint = "Left/right: slower, faster", rows[1].active = true;
    rows[2].name = "Icon", text(rows[2].value, icons[icon].name), rows[2].hint = "[A] the next icon", rows[2].active = true;
    rows[3].name = "Uptime", number(rows[3].value, (KeTickCount - loaded_ms) / 1000);  // information: not selectable
    // More than fit, to show the list scrolling: every third can be selected.
    static const char *const names[] = { "Row 5", "Row 6", "Row 7", "Row 8", "Row 9",
                                         "Row 10", "Row 11", "Row 12", "Row 13", "Row 14" };
    unsigned long n = 4;
    for (u32 i = 0; i < sizeof names / sizeof *names && n < max; i++, n++) {
        rows[n].name = names[i];
        rows[n].active = i % 3 == 2;
        text(rows[n].value, rows[n].active ? "select me" : "info");
        rows[n].hint = rows[n].active ? "[A] does nothing" : NULL;
    }
    return n;
}

static void press(void *context, unsigned long row)
{
    (void)context;
    if (row == 0) presses++;
    if (row == 2) icon = (icon + 1) % (sizeof icons / sizeof *icons), tab.icon = icons[icon].icon;  // read when drawn
}

static void adjust(void *context, unsigned long row, int step)
{
    (void)context;
    if (row == 1 && (step > 0 ? speed < 9 : speed > 0)) speed += step, tab.icon_speed = 25 + 25 * speed;  // 3: 100%
}

// --- the icon ----------------------------------------------------------------------

#define PI 3.14159265f

static float sine(float x)  // any x; 7th-order Taylor on [-pi/2, pi/2]
{
    x -= (int)(x / (2 * PI)) * 2 * PI;
    if (x > PI) x -= 2 * PI;
    if (x < -PI) x += 2 * PI;
    if (x > PI / 2) x = PI - x;
    if (x < -PI / 2) x = -PI - x;
    float x2 = x * x;
    return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42)));
}

static float cosine(float x) { return sine(x + PI / 2); }

static void draw_cube(void *context, const void *api, const OVERLAY_BOX *box, float seconds)
{
    (void)context;
    const GPU *gpu = api;
    static const float corner[8][3] = { { -1, -1, -1 }, { 1, -1, -1 }, { 1, 1, -1 }, { -1, 1, -1 },
                                        { -1, -1, 1 },  { 1, -1, 1 },  { 1, 1, 1 },  { -1, 1, 1 } };
    static const unsigned char face[6][4] = { { 0, 1, 2, 3 }, { 5, 4, 7, 6 }, { 4, 0, 3, 7 },
                                              { 1, 5, 6, 2 }, { 4, 5, 1, 0 }, { 3, 2, 6, 7 } };
    static const unsigned char colour[6][3] = { { 160, 230, 40 }, { 90, 170, 20 }, { 200, 255, 90 },
                                                { 60, 130, 10 },  { 230, 255, 160 }, { 120, 200, 30 } };
    float a = seconds * (0.3f + 0.3f * speed), b = a * 0.7f;
    float ca = cosine(a), sa = sine(a), cb = cosine(b), sb = sine(b);
    float cx = box->x + box->size / 2, cy = box->y + box->size / 2, scale = box->size * 0.22f;
    float sx[8], sy[8];
    for (int i = 0; i < 8; i++) {
        float x = corner[i][0], y = corner[i][1], z = corner[i][2];
        float x1 = ca * x + sa * z, z1 = -sa * x + ca * z;  // about y
        float y2 = cb * y - sb * z1, z2 = sb * y + cb * z1;  // about x
        float f = 4 / (6 + z2);                              // a little perspective
        sx[i] = cx + x1 * scale * f * 1.5f, sy[i] = cy + y2 * scale * f * 1.5f;
    }
    gpu->Begin(GPU_QUADS);
    for (int k = 0; k < 6; k++) {
        const unsigned char *q = face[k];
        float area = (sx[q[1]] - sx[q[0]]) * (sy[q[2]] - sy[q[0]]) - (sy[q[1]] - sy[q[0]]) * (sx[q[2]] - sx[q[0]]);
        if (area <= 0) continue;  // facing away
        gpu->Color4ub(colour[k][0], colour[k][1], colour[k][2], 220);
        for (int i = 0; i < 4; i++) gpu->Vertex3f(sx[q[i]], sy[q[i]], 0);
    }
    gpu->End();
}

// --- loading -----------------------------------------------------------------------

static void title_loaded(void)
{
    loaded_ms = KeTickCount;
    const OVERLAY *overlay = overlay_find();
    if (!overlay) return;
    overlay->add_icon(&(OVERLAY_ICON){ "cube", draw_cube, NULL });
    tab = (OVERLAY_TAB){ "DEMO", icons[icon].icon, "cube", fill, press, adjust, NULL, 25 + 25 * speed, NULL };
    overlay->add_tab(&tab);
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    if (!titlehook_install(info, title_loaded)) return STATUS_UNSUCCESSFUL;
    return STATUS_SUCCESS;
}
