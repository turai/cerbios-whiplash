#pragma once
/* overlay: the in-game menu (overlay.c), its parts' interfaces. */
#include <xboxkrnl/xboxkrnl.h>
#include "../usbpad/api.h"
#include "api.h"
#include "../gpu/api.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

// log.c: a line to E:\Cerbios\overlay.log (and DbgPrint). %s %u %x, width digits.
void note(const char *text, ...);

// files.c (passive level)
HANDLE file_open(const char *path);  // read-only, NULL if missing
bool file_read(HANDLE file, u32 offset, void *buffer, u32 length);
bool file_exists(const char *path);
HANDLE file_create(const char *path);  // for writing, replacing; NULL on failure
HANDLE file_update(const char *path);  // to read and change it, NULL on failure
bool file_write(HANDLE file, u32 offset, const void *buffer, u32 length);
void file_discard(HANDLE file);  // deleted when closed
void dir_make(const char *path);  // if not there
HANDLE dir_open(const char *path);  // to list it, NULL if it cannot be (a partition's root ends in a backslash)
void file_close(HANDLE file);
typedef enum { NO_PARTITION, NOT_MOUNTED, MOUNTING, MOUNTED } Mount;
Mount partition_state(const char *path);
bool disk_mounting(void);

// overlay.c
void sleep_ms(u32 ms);
bool title_at_rest(void);

// screen.c: the picture on screen, found from the display registers.
typedef struct Screen {
    u8 *bits;
    u32 pitch, width, height, bpp;  // bpp 32, 16 (565) or 15 (555)
} Screen;
bool screen_find(Screen *screen);
void screen_dim(const Screen *screen, u32 x0, u32 y0, u32 x1, u32 y1);
void screen_flush(void);
void screen_video_stop(void);  // the title's video layer, which covers the menu; back at the close
void screen_video_back(void);
// The title's brightness curve (gamma ramp): kept at the open, and in its place
// a straight one, in = 0 (the title's) to 1; 0 at the close.
void screen_gamma_keep(void);
void screen_gamma(float in);
// The display: the physical address it scans out from, and showing another
// picture of the same size and format (from the next frame on).
u32 screen_start(void);
void screen_show(u32 physical);
void screen_wait_vblank(void);
void screen_current(Screen *screen);  // bits: the buffer shown now (same mode)  // the next vertical blank begins
void screen_vsync_reset(void);
void screen_rect(const Screen *screen, u32 x0, u32 y0, u32 x1, u32 y1, u32 argb);  // blended
// A triangle in screen pixels (any winding), colour 0xAARRGGBB blended over.
void screen_triangle(const Screen *screen, const float *a, const float *b, const float *c, u32 argb);

// n pixels at (x, y), all on the screen: premultiplied 0xAARRGGBB laid over;
// or argb where the samples in cover say (8 bits a pixel, all set: whole).
void screen_over(const Screen *screen, u32 x, u32 y, const u32 *argb, u32 n);
void screen_cover(const Screen *screen, u32 x, u32 y, const u8 *cover, u32 n, u32 argb);

// backdrop.c: the cached frame and orb, made on first use for this size.
bool backdrop_draw(const Screen *screen);

// font.c: the dash's .xtf fonts, glyphs read from the file as needed.
typedef struct Font {
    HANDLE file;
    u32 range_count, table;
    u32 *ranges;  // (first << 0) | (count << 16)
    u8 *scratch;
    void **cache;  // font_cache(): glyphs kept once read (codes < 256), until font_close
} Font;
extern const u16 font_1252[32];  // the Unicode of text bytes 0x80 to 0x9F
bool font_open(Font *font, const char *path);
void font_close(Font *font);
float text_width(Font *font, const char *text, float size);
// Baseline at y; size = pixels per font unit (about 1.6x the cap height).
void text_draw(Font *font, const Screen *screen, const char *text, float x, float y, float size, u32 argb);
// The same as triangles to a sink (screen pixels, colour 0xAARRGGBB).
typedef void TriSink(void *context, const float *a, const float *b, const float *c, u32 argb);
void text_emit(Font *font, TriSink *sink, void *context, const char *text, float x, float y, float size, u32 argb);
// Squeezed or stretched: wide across, size up (as the dash's non-uniform Text scales).
void text_emit_xy(Font *font, TriSink *sink, void *context, const char *text, float x, float y, float wide, float size,
                  u32 argb);
void text_draw_xy(Font *font, const Screen *screen, const char *text, float x, float y, float wide, float size, u32 argb);
void font_cache(Font *font);  // keep glyphs in memory from now on (for drawing every frame)

#define DASH_DATA "\\Device\\Harddisk0\\Partition2\\xboxdashdata.185ead00\\"
#define FONT_HEAD "\\Device\\Harddisk0\\Partition2\\Xbox.xtf"
#define FONT_BODY "\\Device\\Harddisk0\\Partition2\\XBox Book.xtf"

// menu.c
typedef struct Buttons {
    bool combo, open, up, down, left, right, a, b, x, black, lt, rt, any;  // combo: Back + White; open: that or Guide
} Buttons;
Buttons pad_buttons(const USBPAD *usb);
bool guide_tapped(const USBPAD *usb, bool forget);
bool overlay_add(const OVERLAY_ITEM *item);  // the add of \Device\Overlay
bool overlay_add_tab(const OVERLAY_TAB *tab);
bool overlay_add_icon(const OVERLAY_ICON *icon);
const OVERLAY_ICON *overlay_icon(const char *name);  // NULL: the orb
void menu_init(void);  // at plugin start
extern bool log_timing;  // OVERLAY_LOG: the view's timing in the log, every 3 s it is open
// Paints the menu over the paused title and runs it until B.
// False: the GPU did not draw it (only if it may give up): let the title run a
// little and open again.
bool menu_run(const USBPAD *usb, const Screen *screen, bool may_give_up);
void menu_close(void);  // the close of \Device\Overlay

// browse.c: the FILES and NETWORK tabs. Their rows (fill) are a window that
// rolls over a list of any length, so the menu tells them where the cursor is.
extern const OVERLAY_TAB browse_files, browse_network;
bool browse_network_there(void);               // netiso is loaded
u32 browse_cursor(const OVERLAY_TAB *tab);     // the row to select: when the tab is shown, after press and back
int browse_move(const OVERLAY_TAB *tab, u32 row);  // the cursor moved; the rows moved down by the result
bool browse_back(const OVERLAY_TAB *tab);      // B; false: at the top already
bool browse_long(const OVERLAY_TAB *tab, u32 page);  // more than two pages: left and right go by letters
// To the next (1) or previous (-1) letter's first entry, round the ends; the
// letter, '#' for others, '*' for the pinned and recent games.
char browse_letter(const OVERLAY_TAB *tab, int step);
bool browse_pin(const OVERLAY_TAB *tab, u32 row);  // X: pins the game or takes the pin back; false: no pins here
void browse_init(const char *ini);             // at plugin start
void browse_end(void);                         // the menu closes
bool browse_thread(PKTHREAD thread);           // one of its own, not to be paused with the title

// smart.c: what the hard disk or SSD records about itself.
#define SMART_NONE 0xFFFFFFFFu  // it does not say
typedef struct Smart {
    bool ssd;
    u32 failing;                 // 1: the disk itself warns that it will fail; 0: it sees no problem
    u32 celsius, hours, cycles;  // hours it ran, times it was switched on
    u32 bad, pending;            // sectors replaced by spare ones; unreadable, waiting for that
    u32 life, written;           // SSDs: percentage left, GB written to it so far
} Smart;
bool smart_poll(void);           // every round of the menu: reads it step by step; true: new values
const Smart *smart_values(void);  // NULL: not read yet

// sound.c: silence while the title is paused (its sound chip plays on, the
// same few seconds round and round). Passive level, the title paused.
void sound_off(void);
void sound_on(void);

// clock.c: QueryPerformanceCounter in the title does not count the time paused.
void clock_hook(void);   // the title loaded, not started
void clock_pause(void);  // its threads stand still
void clock_go_on(void);  // they are about to run again

// launch.c: leaving for something else, by a quick reboot. launch_path, _disc
// and _image only prepare it: what is wrong, or NULL and the menu closes.
enum { IMAGE_ISO, IMAGE_CCI, IMAGE_NETWORK };
#define LAUNCH_IMAGE_PATH 0x105  // an image's longest path
void write_code(u8 *to, const void *from, u32 n);  // over write-protected memory
void launch_init(void *hal_return, void *allocate_contiguous);  // at plugin start: these kernel functions
bool launch_leaving(void);  // prepared: nothing more to do here
void launch_go(void);       // the reboot, once the menu has closed
bool launch_in_dashboard(void);     // the paused title is the dashboard
const char *launch_mounted(void);   // the path of the image mounted as the disc, or NULL
const char *launch_path(const char *path);  // "<folder>;<file.xbe>", or "": the dashboard
const char *launch_disc(void);              // the disc in the drive, or the mounted image
const char *launch_image(const char *path, const char *second, int kind);

// view.c: the overlay drawn by gpu.dll every frame (OVERLAY_GPU = True). Open
// it once the dimmed picture is on screen; NULL if it cannot be made (then
// paint with the CPU). A frame: view_begin (background, orb turned for the
// time, frame), the menu's paint through view_sink, view_end (shown).
typedef struct View View;
View *view_open(const GPU *gpu, const Screen *screen);
bool view_short(void);       // it was NULL for lack of memory: trying again would not help
#define VIEW_SPARE_KB 700  // for an icon, a list and the glyphs, beside the pictures
void view_close(View *view);
bool view_begin(View *view, float seconds);
void view_sink(void *view, const float *a, const float *b, const float *c, u32 argb);
void view_end(View *view);
bool view_stuck(const View *view);  // the GPU refuses its frames, one after another
// The menu's paint into its own layer, drawn at twice the size and filtered
// down as the dash does (then shown by every view_begin until drawn again):
// view_menu_begin, the paint through view_sink, view_menu_end. false: no
// layer (out of memory): paint between view_begin and view_end instead.
bool view_menu_begin(View *view);
bool view_menu_end(View *view);  // false: not shown, all of it has to be painted again
// Within begin/end: what follows is part p of the menu (0..VIEW_PARTS-1),
// drawn again alone; parts not named keep what they drew before. -1: none.
#define VIEW_PARTS 4
void view_menu_part(View *view, int part);
// The button pods under the panel, in screen pixels: [0] left (B), [1] right
// (A), each x, y and radius; false if not found.
bool view_buttons(View *view, float pods[2][3]);
// The dash's menu buttons in the panel, top to bottom (screen pixels: left,
// right, centre y, height: the face's box); returns how many (0: none, paint
// flat rows).
#define VIEW_SLOTS 8
u32 view_slots(View *view, float slots[VIEW_SLOTS][4]);
// What view_sink draws from now on, laid out in slot i's box, goes onto that
// button's face in perspective (as the dash's 3D text); -1: flat again.
void view_onto(View *view, int slot);
// The dash's noisy camera: the frame, menu and orb sway slowly (1 degree).
void view_noisy(View *view, bool on);
// Opening and closing: how far the menu is in, 0 (the title's picture) to 1
// (default): it comes in from behind the camera, and goes back there.
// False: no picture to fade from (the menu just shows).
bool view_fade(View *view, float in);
// The same, for text away from the buttons (on their plane, as the dash's
// panel text): laid out around screen point (x, y), drawn on the plane there.
void view_onto_at(View *view, int slot, float x, float y);
// Slot i's button for the menu's paint (as view_sink), lit when selected.
void view_slot(View *view, u32 slot, bool lit);
// A pod like those, drawn at (x, y) with radius r (screen pixels), for the
// menu's paint (as view_sink); mirrored left to right if asked (the right one).
void view_pod(View *view, float x, float y, float r, bool mirror);
// What view_begin draws beside the panel: OVERLAY_ICON_*; custom with
// OVERLAY_ICON_CUSTOM (NULL, or a built-in it cannot load: the orb).
// speed: percent of the turning pace (0: 100).
void view_icon(View *view, u32 icon, const OVERLAY_ICON *custom, u32 speed);

// soft.c: gpu.dll's calls done by the CPU, into memory (slow: for pictures made
// once). stop_when: asked now and then; true: nothing more is drawn.
const GPU *soft_gpu(bool (*stop_when)(void));

// lite.c: the GPU view's look for the CPU paint, where memory is short: still
// pictures of it from the disk (view_bake makes them, on the dashboard), with
// the text drawn over them. One file for each screen size.
#define LITE_MAGIC 0x3154494Cu  // "LIT1"
#define LITE_VERSION 1          // raise when the pictures change
#define LITE_BUFFER 32768
enum { LITE_FRAME, LITE_SLOT, LITE_ICON = LITE_SLOT + 2 * VIEW_SLOTS, LITE_PICTURES = LITE_ICON + 8 };  // slot: plain, lit
typedef struct LitePicture { u32 x, y, w, h, offset; } LitePicture;  // premultiplied 0xAARRGGBB; w 0: none
typedef struct LiteSlot { float x0, x1, y, h, origin[3], across[3], down[3], focal; } LiteSlot;  // as View.slots
typedef struct LiteHead {
    u32 magic, version, width, height;
    u8 xips[3][16];
    u32 slot_count;
    LiteSlot slots[VIEW_SLOTS];
    LitePicture pictures[LITE_PICTURES];
} LiteHead;
void lite_path(char *path, u32 width, u32 height);
bool lite_head(HANDLE file, LiteHead *head, u32 width, u32 height);  // file NULL: opens it itself; false: none that fits

typedef struct Lite Lite;
Lite *lite_open(const Screen *screen);  // NULL: no pictures for this size, or no memory
void lite_close(Lite *lite);
const LiteHead *lite_info(const Lite *lite);
// Where it paints from now on: a buffer that shows the screen from (x, y).
void lite_target(Lite *lite, const Screen *to, int x, int y);
bool lite_picture(Lite *lite, u32 index);  // LITE_*, laid over what falls into the target
u32 lite_icon(const Lite *lite, u32 kind);    // OVERLAY_ICON_*'s picture (the orb's if it has none)
void lite_sink(void *lite, const float *a, const float *b, const float *c, u32 argb);  // smooth edges
u32 free_kb(void);  // menu.c: of the console's memory
bool lite_reserve(Lite *lite, u32 pixels);  // memory for the sink, for targets up to so many
void lite_flush(Lite *lite);               // what the sink still holds
void lite_onto(Lite *lite, int slot);      // as view_onto, view_onto_at
void lite_onto_at(Lite *lite, int slot, float x, float y);
void lite_point(const Lite *lite, float *p);  // where the sink puts a point of the screen
bool lite_hidden(const Lite *lite, float x0, float y0, float x1, float y1);  // none of it falls into the target

// view.c, for lite.c's pictures
bool view_baked(u32 width, u32 height);  // there, and of this dash
bool view_bake(u32 width, u32 height, void (*paint)(View *, const Screen *), bool (*stop)(void));
// menu.c: makes the next pictures that are missing (title running); false: none are, or it cannot
bool menu_bake(bool (*stop)(void));
