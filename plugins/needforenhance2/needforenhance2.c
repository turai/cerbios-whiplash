// needforenhance2: Need for Speed Underground 2 (USA, 4541005A) at 1280x720.
//
// EAGL (EA's renderer) sizes every framebuffer from two globals, so 720p is
// mostly: set them to 1280x720, turn the game's AA off (it doubles the buffer
// width), and ask D3D for a progressive widescreen mode. The 720p buffers need
// ~20 MB more than the game's 55 MB pool, which only a 128 MB console has. The
// kernel hands out contiguous memory below 64 MB only (MmAllocateContiguous-
// MemoryEx clamps the highest page to 0x3fdf), so the clamp is raised while
// this title runs, and a second 20 MB block is added to the game's pool right
// after it is created.
//
// Logs to E:\Cerbios\needforenhance2.log.
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#include "../ini.h"
#include "../titlehook.h"
#include "../perf/api.h"
#include "widescreen_fov.h"

#define LOG_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\needforenhance2.log"
#define TITLE_NFSU2 0x4541005Au
#define STOCK_CLAMP 0x3FDFu
#define EXTRA_POOL (20u << 20)

// Game addresses (NFSU2 USA default.xbe).
#define G_WIDTH 0x0039CDE0u        // EAGL screen width, height follows
#define G_AA 0x0039CDECu           // EAGL antialias flag
#define G_PRESENT_JE 0x000A3B94u   // je over "Flags = WIDESCREEN"
#define G_PRESENT_FLAGS 0x000A3B99u
#define G_FE_AA_ON 0x000AEDB8u     // je to the AA toggle when the front end starts with AA off
#define G_POOL_DONE 0x0004F62Eu    // mov dword [0x3e4378], 1 (after main pool creation)
#define G_POOL 0x003E40A0u         // main pool object
#define G_POOL_ADD 0x0004ED90u     // pool add-free-block (thiscall: pool; block, size)
#define G_POOL_FLAG 0x003E4378u
#define G_HUD_YSCALE 0x0034A8F4u    // float 1/240

static unsigned char *clamp_site;  // imm32 of "mov ecx, 0x3fdf" in MmAllocateContiguousMemoryEx
static ULONG highest_page;          // raised clamp: RAM pages less the stock margin
static const PLUGIN_INFO *plugin;

#define FILE_OPEN_IF_ 3

static void put(char *line, ULONG *used, ULONG capacity, char c)
{
    if (*used + 2 < capacity) line[(*used)++] = c;
}

static HANDLE open_append(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return NT_SUCCESS(NtCreateFile(&file, FILE_APPEND_DATA | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                                   FILE_OPEN_IF_, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE))
               ? file
               : NULL;
}

static void append(HANDLE file, const void *data, ULONG length)
{
    IO_STATUS_BLOCK io;
    LARGE_INTEGER end = { .QuadPart = -1 };
    NtWriteFile(file, NULL, NULL, NULL, &io, (PVOID)data, length, &end);
}

// note("text %x %u", ...): hex or decimal ULONGs only.
static void note(const char *text, ...)
{
    char line[160];
    ULONG used = 0;
    __builtin_va_list args;
    __builtin_va_start(args, text);
    for (; *text; text++) {
        if (*text != '%') {
            put(line, &used, sizeof line, *text);
            continue;
        }
        text++;
        ULONG value = __builtin_va_arg(args, ULONG), base = *text == 'x' ? 16 : 10;
        char digits[12];
        int count = 0;
        do digits[count++] = "0123456789abcdef"[value % base]; while ((value /= base) && count < 12);
        while (count) put(line, &used, sizeof line, digits[--count]);
    }
    __builtin_va_end(args);
    put(line, &used, sizeof line, '\r');
    put(line, &used, sizeof line, '\n');
    line[used] = 0;
    DbgPrint("needforenhance2: %s", line);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;

    HANDLE file = open_append(LOG_FILE);
    if (!file) return;
    append(file, line, used);
    NtClose(file);
}

// Same as titlepatch: game .text is read-only, so write with WP lifted.
static void write_code(void *destination, const void *source, ULONG length)
{
    ULONG flags, cr0;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags));
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000u));
    for (ULONG k = 0; k < length; k++) ((volatile unsigned char *)destination)[k] = ((const unsigned char *)source)[k];
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0) : "memory");
    __asm__ volatile("push %0; popf" ::"r"(flags) : "cc", "memory");
}

static bool matches(ULONG address, const void *expected, ULONG length)
{
    for (ULONG page = address & ~0xFFFu; page < address + length; page += 0x1000)
        if (!MmIsAddressValid((PVOID)page)) return false;
    for (ULONG i = 0; i < length; i++)
        if (((const unsigned char *)address)[i] != ((const unsigned char *)expected)[i]) return false;
    return true;
}

static bool patch(ULONG address, const void *original, const void *replacement, ULONG length)
{
    if (!matches(address, original, length)) {
        note("  %x: original bytes differ, skipped", address);
        return false;
    }
    write_code((void *)address, replacement, length);
    return true;
}

static void set_clamp(ULONG page)
{
    if (*(ULONG *)clamp_site != page) write_code(clamp_site, &page, 4);
}

// Called by the game right after its main pool exists (replaces the 10-byte
// "mov [G_POOL_FLAG], 1"). Runs on the game's thread; keeps its registers.
static void __attribute__((used)) pool_created(void)
{
    *(volatile ULONG *)G_AA = 0;  // again, in case anything reset it
    PVOID block = MmAllocateContiguousMemoryEx(EXTRA_POOL, 0, 0xFFFFFFFF, 0, PAGE_READWRITE);
    if (block) {
        ULONG pool = G_POOL, add = G_POOL_ADD;
        __asm__ volatile("push %2\n"
                         "push %1\n"
                         "call *%3\n"  // thiscall, callee pops its two arguments
                         : "+c"(pool)
                         : "r"((ULONG)block), "r"(EXTRA_POOL), "r"(add)
                         : "eax", "edx", "memory", "cc");
    }
    note("pool: +%u MB at %x", EXTRA_POOL >> 20, (ULONG)block);
    *(volatile ULONG *)G_POOL_FLAG = 1;  // what the replaced instruction did
}

static __attribute__((naked, used)) void pool_created_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushfl\n"
                     "call %P0\n"
                     "popfl\n"
                     "popal\n"
                     "ret\n" ::"i"(pool_created));
}

// The HUD lays out in 640x480, but at 720p the game fits about 565 lines into the
// frame: squished, and the staging sprites below line 480 show. The 2D quad
// drawer 0xa8ae0 reads its y scale (1/240, shared with other 2D code) at these
// sites; they are pointed at this float instead, so it has to stay resident.
static const ULONG hud_y_sites[4] = { 0xA8B41, 0xA8B81, 0xA8BE3, 0xA8C45 };
static const ULONG hud_y_stock = G_HUD_YSCALE;
static float hud_yscale = 1.0f / 204.0f;

// 2D on a 16:9 picture. With the widescreen flag on, the game lays the 2D out
// in 853x480 (x from -106.7 to 746.7); narrowing x to 3/4 around the centre maps
// that onto the frame. The 4:3 layout keeps a TV-safe margin, so objects near
// the sides or the top/bottom are pushed further out. That is decided once per
// FEng object (from its first quad) so text and widgets move as one piece.
// The game's quad is copied first, since it may be cached geometry.
#define G_QUAD_DRAW 0x000A8AE0u   // cdecl (quad *); corners at +0x00/+0x10/+0x20/+0x30, x then y
#define G_FE_OBJECT 0x00143A60u   // FEng: draw one object (thiscall, 2 args)
#define QUAD_BYTES 0x74           // highest field the drawer reads is +0x70
static const unsigned char quad_prologue[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x60 };  // push ebp; mov ebp,esp; sub esp,0x60
static const unsigned char object_prologue[6] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08 }; // push ebp; mov ebp,esp; mov eax,[ebp+8]
int _fltused;  // the MSVC-ABI linker wants this marker once floats are used
static unsigned char quad_copy[QUAD_BYTES] __attribute__((aligned(16)));
static volatile int object_new, object_hud;
static float object_dx, object_dy;
// Side-column race HUD objects: the game already draws them at widescreen
// width, so they keep it and only their place follows the screen edge
// (853-unit edges at -106.7 and 746.7 become 0 and 640). 0: squeezed by 0.75.
static int object_side;
// How far HUD objects near the edges move out, in 853x480 units. Tuned on .27
// with direct RGB capture (no overscan); NFSU2_OVERSCAN=True brings them
// OVERSCAN_PULL closer to the centre for TVs that crop the edges. They can be
// changed live (the log gives their address).
#define OVERSCAN_PULL 40.0f
#define HUD_PUSH_X 146.0f
#define HUD_PUSH_DOWN (-13.0f)
#define HUD_PUSH_UP 46.0f
volatile float hud_push_x = HUD_PUSH_X, hud_push_down = HUD_PUSH_DOWN, hud_push_up = HUD_PUSH_UP;

// NFSU2_TIMING: each distinct race HUD object (first quad's centre and size,
// rounded to 8 units) once, with the push it got, up to HUD_LOG_MAX.
#define HUD_LOG_MAX 96
static bool hud_log;
static int object_menu_log;  // log the next object's first quad (racing with a menu up)
// Frame in which a menu panel (an FEng quad wider than 400 and taller than
// 100 units) was last drawn. The menu flag 0x3fbcfc is also set while the
// in-game GPS is on, so the flag alone cannot tell a menu from driving.
static volatile ULONG menu_panel_frame = 0xFFFFFF00u;
static volatile int object_in_fe;
static ULONG hud_seen[HUD_LOG_MAX], hud_seen_count;
static void hud_log_object(float cx, float cy, float w, float h)
{
    ULONG key = ((ULONG)(cx + 512.0f) / 8) << 20 | ((ULONG)(cy + 512.0f) / 8) << 10 | ((ULONG)w / 8 & 31) << 5 | ((ULONG)h / 8 & 31);
    for (ULONG i = 0; i < hud_seen_count; i++)
        if (hud_seen[i] == key) return;
    if (hud_seen_count == HUD_LOG_MAX) return;
    hud_seen[hud_seen_count++] = key;
    note("hud object: centre %d,%d size %dx%d, side %d, dx %d dy %d", (int)cx, (int)cy, (int)w, (int)h, object_side,
         (int)object_dx, (int)object_dy);
}

static void *__attribute__((used)) narrow_quad(const unsigned char *quad)
{
    for (int i = 0; i < QUAD_BYTES; i++) quad_copy[i] = quad[i];
    float *x[4], *y[4];
    for (int i = 0; i < 4; i++) {
        x[i] = (float *)(quad_copy + 0x10 * i);
        y[i] = (float *)(quad_copy + 0x10 * i + 4);
    }
    float lo = *x[0], hi = *x[0], top = *y[0], bottom = *y[0];
    for (int i = 1; i < 4; i++) {
        if (*x[i] < lo) lo = *x[i];
        if (*x[i] > hi) hi = *x[i];
        if (*y[i] < top) top = *y[i];
        if (*y[i] > bottom) bottom = *y[i];
    }
    // Outside the 853x480 area (the game stages sprites below the screen and
    // keeps debug text such as "EVENT HANDLER" above it). Send it far away so
    // it cannot drift into view.
    if (hi <= -106.7f || lo >= 746.7f || top >= 480.0f || bottom <= 0.0f) {
        for (int i = 0; i < 4; i++) *x[i] = -100000.0f;
        return quad_copy;
    }
    if (object_in_fe && hi - lo > 400.0f && bottom - top > 100.0f) menu_panel_frame = *(volatile ULONG *)0x3EA5E8;
    if (object_new) {  // first quad of an object decides its push
        object_new = 0;
        if (object_menu_log) {
            object_menu_log = 0;
            float lcx = (lo + hi) * 0.5f, lcy = (top + bottom) * 0.5f;
            if (lcy < 300.0f && (lcx < 640.0f / 3 || (lcx < 1280.0f / 3 && lcy < 200.0f))) hud_log_object(lcx, lcy, hi - lo, bottom - top);
        }
        object_dx = object_dy = 0.0f;
        object_side = 0;
    }
    if (object_hud == 1) {
        object_hud = 2;
        float cx = (lo + hi) * 0.5f, cy = (top + bottom) * 0.5f;
        // Only the side columns move: upper half up, lower half down. The
        // position box is several objects, and the opponent/direction markers
        // around the map are separate objects that can sit above it, so there is
        // no middle band. Centred messages and countdowns stay where they are.
        object_dx = cx < 640.0f / 3 ? -hud_push_x : cx > 1280.0f / 3 ? hud_push_x : 0.0f;
        // Right column: the position box (several objects reaching down to
        // about line 200) goes up, the speedometer down. Left column: only the
        // map and its markers at the bottom go down; the free-roam phone panel
        // and its icons sit at mid height as separate objects and must move
        // together, so nothing else there moves vertically.
        if (object_dx == 0.0f) object_dy = 0.0f;
        else if (object_dx > 0.0f) object_dy = cy < 240.0f ? -hud_push_up : hud_push_down;
        else object_dy = cy >= 300.0f ? hud_push_down : 0.0f;
        object_side = cx < 640.0f / 3 ? -1 : cx > 1280.0f / 3 ? 1 : 0;

    }
    for (int i = 0; i < 4; i++) {
        if (object_side < 0) *x[i] = *x[i] + object_dx + 106.7f;
        else if (object_side > 0) *x[i] = *x[i] + object_dx - 106.7f;
        else *x[i] = 320.0f + (*x[i] + object_dx - 320.0f) * 0.75f;
        *y[i] += object_dy;
    }
    return quad_copy;
}

// Jumped to from the drawer's first 6 bytes; swaps the argument for the narrowed
// copy, runs the replaced prologue and continues in the game.
static __attribute__((naked, used)) void quad_draw_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushfl\n"
                     "pushl 40(%%esp)\n"  // the quad (past flags, 8 regs, return address)
                     "call %P0\n"
                     "addl $4, %%esp\n"
                     "movl %%eax, 40(%%esp)\n"
                     "popfl\n"
                     "popal\n"
                     "pushl %%ebp\n"
                     "movl %%esp, %%ebp\n"
                     "subl $0x60, %%esp\n"
                     "pushl %1\n"
                     "ret\n" ::"i"(narrow_quad),
                     "i"(G_QUAD_DRAW + sizeof quad_prologue));
}

// Only the race HUD is pushed outward; menus, the pause menu included, keep
// the 4:3 layout. Found by comparing memory snapshots.
#define G_GAMEFLOW 0x00428E34u   // GAMEFLOW_STATE_*: 3 in the front end, 6 racing
#define GAMEFLOW_RACING 6
#define G_MENU_UP 0x003FBCFCu    // 1 while a menu screen is up (front end or pause), 0 while driving

static void __attribute__((used)) object_starts(void)
{
    if (hud_log) {  // diagnostics: game state / menu flag changes
        static ULONG last = 0xFFFFFFFF;
        ULONG now = *(volatile ULONG *)G_GAMEFLOW << 8 | *(volatile ULONG *)G_MENU_UP;
        if (now != last) {
            last = now;
            note("hud: game state %u, menu up %u (frame %u)", now >> 8, now & 0xFF, *(volatile ULONG *)0x3EA5E8);
        }
    }
    object_new = 1;
    object_in_fe = 1;
    ULONG frame = *(volatile ULONG *)0x3EA5E8;
    bool menu = *(volatile ULONG *)G_MENU_UP && frame - menu_panel_frame <= 1;
    object_hud = *(volatile ULONG *)G_GAMEFLOW == GAMEFLOW_RACING && !menu ? 1 : 0;  // 1: push still to be decided
    if (hud_log && object_hud) object_menu_log = 1;
}

// The rear-view mirror is one quad at fixed 640x480 spots (x 200-440, y 25-105)
// drawn outside FEng: without this it took the push of the last HUD object.
// It gets the upward HUD push instead (46, overscan included), so its top lines
// up with the free-roam bank box: at the stock spot, with the HUD's taller y
// scale, it reached down onto the GPS arrow. Tuned live in xemu together with
// the arrow tilt below. The quad is the caller's local, rebuilt every frame.
#define G_MIRROR_QUAD_CALL 0x000AE97Du
typedef void (*quad_draw_fn)(void *quad, ULONG a, ULONG b);
static void mirror_quad(void *quad, ULONG a, ULONG b)
{
    object_new = 1;
    object_hud = 0;
    object_in_fe = 0;
    for (int i = 0; i < 4; i++) ((float *)((unsigned char *)quad + 0x10 * i))[1] -= hud_push_up;
    ((quad_draw_fn)G_QUAD_DRAW)(quad, a, b);
}

// The light pass (0xac560) draws every lamp and light into a texture of the
// frame's size and adds it onto the frame. It first wipes that texture by
// drawing a full-screen white 16x16 texture with a blend that leaves black
// (0xa4100): 2.2 ms at 720p. A colour-only D3D Clear to black does the same
// for much less (no texture, no blend reads). Profiled on .27; no trails seen
// in the game, so nothing relied on the old contents.
#define G_LIGHT_WIPE_CALL 0x000AC5E7u  // call 0xa4100 (cdecl, the caller pops 0x14)
#define G_SPRITE_QUAD 0x000A4100u
#define G_CLEAR 0x002EBAB0u            // D3DDevice_Clear (stdcall: count, rects, flags, colour, z, stencil)
#define CLEAR_TARGET 0xF0u
typedef void(__attribute__((stdcall)) * clear_fn)(ULONG count, const void *rects, ULONG flags, ULONG colour, float z, ULONG stencil);
static bool lamps_on_frame;  // see light_pass() below
static void light_wipe(ULONG a, ULONG b, ULONG c, ULONG d, ULONG e)
{
    (void)a, (void)b, (void)c, (void)d, (void)e;
    if (lamps_on_frame) return;
    ((clear_fn)G_CLEAR)(0, NULL, CLEAR_TARGET, 0, 1.0f, 0);
}

// The free-roam GPS arrow (MARKER_GPS_AID, drawn by 0x1db0b0) sits 10 units
// in front of the camera, tilted up by a quarter of the horizontal FOV (the
// half-FOV angle times 0.5, shared constant 0x3408bc). The 16:9 FOV is wider
// horizontally only, so the tilt grew and the arrow rose into the mirror. A
// factor of 0.41 gives back about the 4:3 tilt (tan(h/2) grows by 4/3: the
// half angle by ~1/0.82 for usual FOVs). Read through this float instead
// (changeable live; address in the log).
#define G_ARROW_TILT_READ 0x001DB175u  // operand of fmul dword [0x3408bc]
static const ULONG stock_arrow_tilt = 0x003408BCu;
volatile float arrow_tilt = 0.41f;

// Jumped to from the FEng object drawer's first 6 bytes: a new object starts.
static __attribute__((naked, used)) void fe_object_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushfl\n"
                     "call %P0\n"
                     "popfl\n"
                     "popal\n"
                     "pushl %%ebp\n"
                     "movl %%esp, %%ebp\n"
                     "movl 8(%%ebp), %%eax\n"
                     "pushl %1\n"
                     "ret\n" ::"i"(object_starts),
                     "i"(G_FE_OBJECT + sizeof object_prologue));
}

#define JUMP 0xE9
#define CALL 0xE8
static void hook(ULONG site, const unsigned char *prologue, void (*entry)(void), unsigned char kind)
{
    unsigned char jump[6] = { kind, 0, 0, 0, 0, 0x90 };
    ULONG to_entry = (ULONG)entry - (site + 5);
    for (int i = 0; i < 4; i++) jump[1 + i] = (unsigned char)(to_entry >> (8 * i));
    patch(site, prologue, jump, sizeof jump);
}

// The 2D (menus, HUD) is scaled by 576/W and 448/H of the render size
// (0xae5cd fild W, 0xae5dc fild H): a smaller render size made it bigger. The
// reads use this fixed size instead, the one the HUD was tuned at on hardware,
// so the 2D looks the same at every render size.
#define G_2D_WIDTH_READ 0x000AE5CFu   // operand of fild dword [0x39cde0]
#define G_2D_HEIGHT_READ 0x000AE5DEu  // operand of fild dword [0x39cde4]
static const ULONG layout_size[2] = { 1024, 576 };
static const ULONG stock_width_global = 0x0039CDE0u, stock_height_global = 0x0039CDE4u;

// Render size: EAGL draws everything at this size; the scaler below shows it at
// 1280x720. NFSU2_RENDERWIDTH in plugins.ini, a multiple of 64 from 640 to 1280,
// height 9/16 of it. 1280, the default, is native 720p: no scaler.
#define OUT_W 1280
#define OUT_H 720
static ULONG render_w = OUT_W, render_h = OUT_H;

// Speed zoom blur (0xa9180) copies the frame into a buffer at a fixed downscale
// of 2 into 320x240 (and 320x120 halves), sized for 640x480. At a larger frame
// it takes only the top-left part: a ghost copy of the scene, stretched from the
// top-left, at speed. The downscale goes to 4 and the buffers follow the render
// size (render/4, halves render/8 high); the memory the game allocates for them
// (320x240x4) still fits.
enum blur_value { BLUR_W, BLUR_H, BLUR_HALF_H, BLUR_HALF_OFFSET, BLUR_FACTOR };
struct site { ULONG address; ULONG stock; unsigned char bytes; enum blur_value value; };
static const struct site blur_sites[] = {
    { 0x9C065, 0x140, 4, BLUR_W }, { 0x9C087, 0x140, 4, BLUR_W }, { 0x9C0BA, 0x140, 4, BLUR_W },
    { 0x9C0D6, 0x140, 4, BLUR_W }, { 0x9C0F8, 0x140, 4, BLUR_W }, { 0x9C114, 0x140, 4, BLUR_W },
    { 0x9C13C, 0x140, 4, BLUR_W }, { 0x9C158, 0x140, 4, BLUR_W }, { 0x9C180, 0x140, 4, BLUR_W },
    { 0x9C19C, 0x140, 4, BLUR_W },
    { 0x9C060, 0xF0, 4, BLUR_H }, { 0x9C082, 0xF0, 4, BLUR_H },
    { 0x9C0B8, 0x78, 1, BLUR_HALF_H }, { 0x9C0D4, 0x78, 1, BLUR_HALF_H }, { 0x9C0F6, 0x78, 1, BLUR_HALF_H },
    { 0x9C112, 0x78, 1, BLUR_HALF_H }, { 0x9C13A, 0x78, 1, BLUR_HALF_H }, { 0x9C156, 0x78, 1, BLUR_HALF_H },
    { 0x9C17E, 0x78, 1, BLUR_HALF_H }, { 0x9C19A, 0x78, 1, BLUR_HALF_H },
    { 0x9C127, 0x25800, 4, BLUR_HALF_OFFSET }, { 0x9C16B, 0x25800, 4, BLUR_HALF_OFFSET },  // second half
    { 0xA93E7, 0x02, 1, BLUR_FACTOR }, { 0xA93E9, 0x02, 1, BLUR_FACTOR },  // copy downscale (push 2, push 2)
};
#define BLUR_SITES (sizeof blur_sites / sizeof blur_sites[0])

static bool blur_sites_match(void)
{
    for (unsigned i = 0; i < BLUR_SITES; i++)
        if (!matches(blur_sites[i].address, &blur_sites[i].stock, blur_sites[i].bytes)) return false;
    return true;
}

static void patch_blur(void)
{
    ULONG w = render_w / 4, h = render_h / 4, half = render_h / 8;
    for (unsigned i = 0; i < BLUR_SITES; i++) {
        ULONG ours = blur_sites[i].value == BLUR_W ? w : blur_sites[i].value == BLUR_H ? h
                   : blur_sites[i].value == BLUR_HALF_H ? half : blur_sites[i].value == BLUR_HALF_OFFSET ? w * half * 4 : 4;
        patch(blur_sites[i].address, &blur_sites[i].stock, &ours, blur_sites[i].bytes);
    }
}

// Raindrops on the camera (0xa6530): each drop copies the frame behind it into a small
// picture and draws that back, bent like by a lens. Position and size are made for a
// 640x480 frame: at 1280x720 the drops fell on the top left part only, half as big as in
// the original. The picture's sides must be powers of two: 32 as in the stock game, or 64.
enum drop_value { DROP_SIDE, DROP_LAST, DROP_BYTES, DROP_WIDTH, DROP_HEIGHT, DROP_HALF };
static const struct { ULONG address, stock, bytes; enum drop_value value; } drop_sites[] = {
    { 0x9C236, 0x1000, 4, DROP_BYTES },  // the picture's memory
    { 0x9C257, 32, 1, DROP_SIDE }, { 0x9C259, 32, 1, DROP_SIDE },  // as a render target
    { 0x9C27A, 32, 1, DROP_SIDE }, { 0x9C27C, 32, 1, DROP_SIDE },  // as a texture
    { 0xA6A03, 32, 1, DROP_SIDE }, { 0xA6A06, 32, 1, DROP_SIDE },  // the square in the frame
    { 0xA678D, 0x41FC0000, 4, DROP_LAST }, { 0xA67A7, 0x41FC0000, 4, DROP_LAST },  // 31.5, the copy's far corner
    { 0xA67B7, 0x41FC0000, 4, DROP_LAST }, { 0xA67E1, 0x41FC0000, 4, DROP_LAST },
    { 0xA69B1, 0x0034A990, 4, DROP_WIDTH },   // fmul [640.0]
    { 0xA6934, 0x43F00000, 4, DROP_HEIGHT },  // 480.0
    { 0xA6922, 0x43700000, 4, DROP_HALF }, { 0xA692B, 0x43700000, 4, DROP_HALF },  // 240.0, split screen
};
#define DROP_SITES (sizeof drop_sites / sizeof drop_sites[0])
static float drop_width;

static bool drop_sites_match(void)
{
    for (unsigned i = 0; i < DROP_SITES; i++)
        if (!matches(drop_sites[i].address, &drop_sites[i].stock, drop_sites[i].bytes)) return false;
    return true;
}

static void patch_drops(void)
{
    union { ULONG whole; float number; } ours[] = {
        [DROP_SIDE].whole = render_w > 1024 ? 64 : 32,
        [DROP_WIDTH].whole = (ULONG)&drop_width,
        [DROP_HEIGHT].number = (float)(int)render_h,
        [DROP_HALF].number = (float)(int)(render_h / 2),
    };
    ULONG side = ours[DROP_SIDE].whole;
    ours[DROP_LAST].number = (float)(int)side - 0.5f;
    ours[DROP_BYTES].whole = side * side * 4;
    drop_width = (float)(int)render_w;
    for (unsigned i = 0; i < DROP_SITES; i++)
        patch(drop_sites[i].address, &drop_sites[i].stock, &ours[drop_sites[i].value], drop_sites[i].bytes);
}

// The scaler. D3D gets two 1280x720 surfaces of ours as its screen buffers
// (CreateDevice and the Reset after it). EAGL draws everything into its own
// back buffer object 0x3e8010, render_w x render_h: the game and the movie
// library get that one when they ask D3D for the back buffer, and the game's
// own mirroring of D3D's flip is off, so it is one plain target. Before each
// Present, its frame is stretched over D3D's current back buffer with the
// game's full-screen composite.
#define G_CREATE_CALL 0x000A279Au   // call Direct3D_CreateDevice (params = 5th argument)
#define G_RESET_CALL 0x000A3BB1u    // call D3DDevice_Reset (params = only argument)
#define G_CREATE_DEVICE 0x002E6200u
#define G_RESET 0x002E9820u
// D3DDevice_Swap (stdcall, flags): Present is Swap(0). Not 0x2e9720: that
// only inserts a fence and kicks the push buffer, and the game calls it after
// every render-to-texture pass, up to 15 times a frame.
#define G_SWAP 0x002EB7F0u
// The Swaps that show a frame: the frame loop and the movie library (two).
// The ones at 0x1c1a33/0x1c1a4e/0x1c1bb7 clear the screen at startup.
#define SWAP_SITES 3
static const ULONG swap_calls[SWAP_SITES] = { 0xAEDDC, 0x223FEC, 0x224A19 };
// The movie library (its own D3D wrapper) can reset the device with its own
// params: no buffer surfaces, its own size. Its Resets do nothing.
static const ULONG movie_resets[3] = { 0x2246D7, 0x2256BB, 0x225740 };
// The movie library's default screen size (mov eax, 640 / mov eax, 480):
// movies are laid out for it, so it follows the render size.
#define G_MOVIE_WIDTH 0x002267B8u
#define G_MOVIE_HEIGHT 0x002267C6u
static const ULONG movie_width = 640, movie_height = 480;
// GetBackBuffer / GetDepthStencilSurface outside D3D: the game (4 each) and
// the movie library. They get EAGL's surfaces, as in the stock game.
#define G_GET_BACK_BUFFER 0x002E9B50u    // stdcall (index), AddRefs
#define G_GET_DEPTH 0x002E9ED0u          // no arguments, AddRefs
#define G_ADDREF 0x002ECB20u             // stdcall (resource)
static const ULONG back_buffer_calls[9] = { 0x9B37B, 0x9B3BF, 0x9B408, 0x9B455,
                                            0x224A26, 0x224A3D, 0x225393, 0x2259D6, 0x225FDC };
static const ULONG depth_calls[5] = { 0x9B383, 0x9B3C7, 0x9B410, 0x9B45D, 0x224A31 };
// With AA off the game swaps its target's memory with the front buffer's
// after every Present, to follow D3D's flip. Off: follow_flip() does it.
#define G_FLIP_MIRROR 0x000AEDFAu  // jne over the swap -> jmp
static const unsigned char flip_jne = 0x75, flip_jmp = 0xEB;
#define G_DEVICE 0x002F7798u             // D3D device pointer
#define G_SET_RENDER_TARGET 0x002E98D0u  // stdcall (surface, depth)
#define G_SET_VIEWPORT 0x002E9EF0u       // stdcall (D3DVIEWPORT8 *)
#define G_SURFACE_HEADER 0x002FA1C4u     // XGSetSurfaceHeader, stdcall (w, h, format, surface, data, pitch)
#define G_TEXTURE_HEADER 0x002FA205u     // XGSetTextureHeader, stdcall (w, h, levels, usage, format, pool, texture, data, pitch)
#define G_COMPOSITE 0x000A4100u          // cdecl (mode, texture, colour, src blend, dst blend)
#define G_EAGL_TARGET 0x003E8010u
#define G_EAGL_DEPTH 0x003E9D68u
#define FORMAT_X8R8G8B8 0x12
typedef void __attribute__((stdcall)) (*set_render_target_fn)(void *, void *);
typedef void __attribute__((stdcall)) (*set_viewport_fn)(const void *);
typedef void __attribute__((stdcall)) (*surface_header_fn)(ULONG, ULONG, ULONG, void *, ULONG, ULONG);
typedef void __attribute__((stdcall)) (*texture_header_fn)(ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, void *, ULONG, ULONG);
typedef void __attribute__((stdcall)) (*addref_fn)(void *);
typedef void (*composite_fn)(ULONG, void *, ULONG, ULONG, ULONG);
typedef ULONG (__attribute__((stdcall)) *swap_fn)(ULONG flags);
// The game's cached SetRenderState (cdecl: state, value). The composite only
// sets the pixel shader; the rest is whatever the game drew last (alpha test
// on with the frame's alpha left most of the screen black).
#define G_SET_STATE 0x00099650u
typedef void (*set_state_fn)(ULONG, ULONG);
static const ULONG stretch_states[][2] = {
    { 0x3C, 0 },           // ALPHATESTENABLE
    { 0x40, 0 },           // ZWRITEENABLE
    { 0x43, 0x01010101 },  // COLORWRITEENABLE all
    { 0x8F, 0 },           // ZENABLE
    { 0x90, 0 },           // STENCILENABLE
    { 0x93, 0 },           // CULLMODE none
};
static ULONG frame_texture[16] __attribute__((aligned(16)));    // over EAGL's target, render size
static bool scaler_ready;
static ULONG movie_reset_count;

// A third frame buffer (NFSU2_THIRDBUFFER, on by default). With two, the GPU cannot begin
// a frame before the last one is on the screen: 34 ms of work then take 50. With a third
// it goes on at once, and a frame that takes longer now and then is still in time. D3D can
// do it (BackBufferCount 2, a surface of ours); see hold_back() for the pad's part of it.
// The game makes two of the GPU's eight "tiles" (fast memory areas) for its two frame
// buffers and one for the depth. Ours get their own.
#define G_GAME_TILES 0x0009B230u  // cdecl, no arguments: sets tiles 0 to 2
#define G_SET_TILE 0x002EA630u    // stdcall (index, D3DTILE *)
#define FIRST_TILE 3
static const ULONG tile_calls[2] = { 0xA27AE, 0xA3B05 };
struct tile { ULONG flags, memory, size, pitch, z_start, z_offset; };
typedef void __attribute__((stdcall)) (*set_tile_fn)(ULONG, const struct tile *);
static ULONG out_memory[3];                                     // our screen buffers, 1280x720: two for the scaler, and the third
static ULONG out_surface[3][16] __attribute__((aligned(16)));
static bool third_buffer, three;                                // wanted; in use

static bool make_buffer(int i)
{
    if (out_memory[i]) return true;
    out_memory[i] = (ULONG)MmAllocateContiguousMemoryEx(OUT_W * OUT_H * 4, 0, 0xFFFFFFFF, 0x4000, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!out_memory[i]) return false;
    ((surface_header_fn)G_SURFACE_HEADER)(OUT_W, OUT_H, FORMAT_X8R8G8B8, out_surface[i], out_memory[i] & 0x7FFFFFFF, 0);
    return true;
}

// The game's parameters for CreateDevice and Reset (D3DPRESENT_PARAMETERS).
static void __attribute__((used)) fix_params(ULONG *params)
{
    note("device: %ux%u, movie resets skipped %u", params[0], params[1], movie_reset_count);
    if (render_w != OUT_W) {
        if (!make_buffer(0) || !make_buffer(1)) {
            note("scaler: no memory for the screen buffers");
            return;
        }
        scaler_ready = true;
        params[0] = OUT_W;
        params[1] = OUT_H;
        params[0x34 / 4] = (ULONG)out_surface[0];
        params[0x38 / 4] = (ULONG)out_surface[1];
        params[0x40 / 4] = 0;  // no depth: EAGL sets its own with its target
        note("scaler: %ux%u shown at %ux%u", render_w, render_h, OUT_W, OUT_H);
    }
    if (!third_buffer) return;
    three = make_buffer(2);
    if (three) {
        params[0x0C / 4] = 2;  // back buffers
        params[0x3C / 4] = (ULONG)out_surface[2];
    }
    MM_STATISTICS memory = { .Length = sizeof memory };
    MmQueryStatistics(&memory);
    note(three ? "third frame buffer at %x, %u MB free" : "no memory for a third frame buffer (%x), %u MB free", out_memory[2], memory.AvailablePages >> 8);
}

static void set_tiles(void)
{
    ((void (*)(void))G_GAME_TILES)();
    for (ULONG i = 0; i < 3; i++) {
        if (!out_memory[i]) continue;
        const struct tile tile = { .memory = out_memory[i], .size = OUT_W * OUT_H * 4, .pitch = OUT_W * 4 };
        ((set_tile_fn)G_SET_TILE)(FIRST_TILE + i, NULL);
        ((set_tile_fn)G_SET_TILE)(FIRST_TILE + i, &tile);
    }
}

// After every Swap the game's pointers follow D3D's. The effects read the "front" texture,
// where the game's own color filter puts a copy of the frame before it is drawn over. That
// filter is gone (NFSU2_COLORFILTER), so they read the frame itself.
#define G_BACK_TEXTURE_DATA 0x003E9894u
#define G_FRONT_TEXTURE_DATA 0x003E99B8u
static void follow_flip(void)
{
    volatile ULONG *target = (volatile ULONG *)G_EAGL_TARGET;  // Common, Data, ...
    if (!scaler_ready) {
        target[1] = (*(const ULONG *const *)(*(ULONG *)G_DEVICE + 0x1A14))[1];  // D3D's buffer 0: drawn next
        *(volatile ULONG *)G_BACK_TEXTURE_DATA = target[1];
    }
    *(volatile ULONG *)G_FRONT_TEXTURE_DATA = target[1];
}

static __attribute__((naked, used)) void create_device_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushfl\n"
                     "pushl 56(%%esp)\n"  // params: past flags, 8 registers, return address, 4 arguments
                     "call %P0\n"
                     "addl $4, %%esp\n"
                     "popfl\n"
                     "popal\n"
                     "pushl %1\n"
                     "ret\n" ::"i"(fix_params), "i"(G_CREATE_DEVICE));
}

static __attribute__((naked, used)) void reset_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushfl\n"
                     "pushl 40(%%esp)\n"  // params: past flags, 8 registers, return address
                     "call %P0\n"
                     "addl $4, %%esp\n"
                     "popfl\n"
                     "popal\n"
                     "pushl %1\n"
                     "ret\n" ::"i"(fix_params), "i"(G_RESET));
}

static __attribute__((naked, used)) void movie_reset_entry(void)
{
    __asm__ volatile("incl %0\n"
                     "xorl %%eax, %%eax\n"
                     "ret $4\n" ::"m"(movie_reset_count));
}

static void *__attribute__((stdcall, used)) eagl_back_buffer(ULONG index)
{
    (void)index;
    ((addref_fn)G_ADDREF)((void *)G_EAGL_TARGET);
    return (void *)G_EAGL_TARGET;
}

static void *__attribute__((used)) eagl_depth(void)
{
    ((addref_fn)G_ADDREF)((void *)G_EAGL_DEPTH);
    return (void *)G_EAGL_DEPTH;
}

// NFSU2_TIMING=True: every TIMING_WINDOW Presents (about a second), seconds
// since the race started, average frame time, time waiting in Present (the
// GPU is behind), the slowest frame and the hitches, in ms.
#define TIMING_WINDOW 32
static bool want_timing;
static unsigned long long timing_last, timing_frame, timing_wait, timing_stretch;
static ULONG timing_count, timing_state;
static ULONGLONG timing_perf, race_start_perf;
// Hitches: one frame over 40 ms is shown a vblank late (50 ms instead of 33)
// and looks choppy even when the average is near 30. CPU cycles in 40 ms:
// assumed 802 MHz until the first window measures it.
static unsigned long long slow_frame_cycles = 32080000ull;
static float cycles_per_ms = 802000.0f;
static unsigned long long timing_max;
// The game takes its time from the CPU's cycle counter and a fixed 733 MHz, so it
// runs too fast on an overclocked console unless Cerbios (AdvCPUSupport) replaces the
// read (0f 31) by its own (cd 2a). The log compares the steps with the real time.
#define G_CLOCK_READ 0x0021ADCFu
#define G_GAME_STEP 0x00428A0Cu  // float: seconds the game moves on in this frame
static float timing_steps;
static ULONGLONG timing_line;  // when the last timing line was written
static const PERF *perf_plugin;  // for the chips' load; NULL without perf.dll
static ULONG timing_slow;
static unsigned long long cycles(void)
{
    unsigned long long value;
    __asm__ volatile("rdtsc" : "=A"(value));
    return value;
}

// Every placed model has a record (0x44 bytes: name, three name hashes, at
// +0x30 the full, middle and simplest model, +0x3c radius). 0x1c69c0 works out
// the model's size on screen and picks one: reflections get the simplest, the
// mirror the middle, the main view only ever the full or the middle one, so a
// tree 900 m away has all its leaves. NFSU2_FARLOD = N: plants (XT_...) that
// look smaller than N, by the game's own number, get the simplest one.
#define G_MODEL_CHOICE 0x001C6AFDu  // mov ecx, [esi+0x30] ; test ecx, ecx ; je
#define G_MODEL_FULL 0x001C6B04u
#define G_MODEL_MIDDLE 0x001C6B50u
#define G_MODEL_CHOSEN 0x001C6B7Bu
static const unsigned char model_choice_stock[7] = { 0x8B, 0x4E, 0x30, 0x85, 0xC9, 0x74, 0x4C };
static ULONG far_size, __attribute__((used)) far_below, __attribute__((used)) far_plants_only = 1;

// esi = the record, [ebp-4] = size on screen; eax, ecx and edx are free.
static void __attribute__((naked)) model_choice(void)
{
    __asm__ volatile("movl -4(%%ebp), %%ecx\n"
                     "cmpl %0, %%ecx\n"
                     "jge 2f\n"
                     "cmpl $0, %1\n"
                     "je 1f\n"
                     "cmpb $0x54, 1(%%esi)\n"
                     "jne 2f\n"
                     "1: movl 0x38(%%esi), %%ecx\n"
                     "testl %%ecx, %%ecx\n"
                     "je 2f\n"
                     "cmpl $0, 0xC(%%ecx)\n"  // not loaded
                     "je 2f\n"
                     "pushl %2\n"
                     "ret\n"
                     "2: movl 0x30(%%esi), %%ecx\n"
                     "testl %%ecx, %%ecx\n"
                     "je 3f\n"
                     "pushl %3\n"
                     "ret\n"
                     "3: pushl %4\n"
                     "ret\n" ::"m"(far_below), "m"(far_plants_only), "i"(G_MODEL_CHOSEN), "i"(G_MODEL_FULL), "i"(G_MODEL_MIDDLE));
}

// Test only: NFSU2_PROFILE = list of game functions (hex, "addr" or "addr:N"
// for ret N, or "site@N" for one call: the call is dropped and the N bytes of
// arguments the callee would pop are popped). While racing, each in turn is
// switched off and on every
// PROFILE_HALF frames, four times, and the frame times of the two states are
// compared: neighbouring half-seconds show nearly the same scene, so the
// difference is what the function costs. The picture blinks meanwhile. After
// every round through the list that round's numbers are logged.
#define PROFILE_MAX 16
#define PROFILE_HALF 16
static ULONG profile_address[PROFILE_MAX], profile_pop[PROFILE_MAX], profile_count;
#define PROFILE_SITE 0x80000000u  // in profile_pop: a call site
static unsigned char profile_original[PROFILE_MAX][5];
static ULONG profile_index, profile_frame, profile_round;
static bool profile_off, profile_ready, profile_running;
static float profile_sum[PROFILE_MAX][2];
static ULONG profile_n[PROFILE_MAX][2];

// One entry may be the headlights' reach instead of code: its address in the
// list is the stock float's (3996b0). "Off" is then NFSU2_HEADLIGHTRANGE, "on"
// the stock 100 m.
#define PROFILE_REACH 0x003996B0u
#define G_HEADLIGHT_FAR_READ 0x000A242Du   // operand of mov edx, [0x3996b0]
static float headlight_far = 100.0f, headlight_short = 100.0f;

// The world pass draws every placed model in view, however small it looks: 3472
// draws at the hillside road, a third of them guardrail pieces about 12 pixels
// wide, up to 700 m away (counted in xemu). 0x1c6ef0 walks the list of visible
// models (12 bytes each: model | 2 flags, matrix, instance); at 0x1c6fe8 the
// main view now leaves out walls (XW...) and plants (XT...) that look smaller
// than NFSU2_MINSIZE pixels. Pieces with a lamp stay: they have more than 3
// materials. So do terrain (no matrix), houses, street lights and the horizon.
#define G_WORLD_ENTRY 0x001C6FE8u  // and ecx, -4 ; mov [0x43d170], ecx
#define G_WORLD_DRAW 0x001C6FF1u
#define G_WORLD_NEXT 0x001C70D4u
#define G_WORLD_MODEL 0x0043D170u
#define G_MAIN_VIEW 0x003F5B30u
#define PIXELS_AT_1M 760.0f  // pixels 1 m takes at 1 m distance in a 1280 wide picture (about 80 degrees)
#define DRAW_ALL 1e18f
static const unsigned char world_entry_stock[9] = { 0x83, 0xE1, 0xFC, 0x89, 0x0D, 0x70, 0xD1, 0x43, 0x00 };
static ULONG min_pixels, small_left_out;  // left out since the last timing line
// Left out when size^2 * this is less than distance^2.
static float small_scale = DRAW_ALL, small_scale_set = DRAW_ALL;

// Test only, "1c6fe8:N" in NFSU2_PROFILE: one kind of model left out, by the
// second letter of its name: 84 XT plants, 87 XW walls and mansions, 66 XB
// buildings, 79 XO things; 1 = all that is not X..., mostly terrain.
static ULONG kind_left_out;
static ULONG camera_seen[3];  // the main view's position (floats), for the logs

static bool __attribute__((used)) too_small(ULONG entry, const float *matrix, const float *camera)
{
    const unsigned char *solid = *(const unsigned char *const *)((entry & ~3u) + 0xC);
    for (int i = 0; i < 3; i++) camera_seen[i] = ((const ULONG *)camera)[i];
    if (!solid) return false;
    if (kind_left_out && (solid[0xA4] == 'X' ? solid[0xA5] : 1) == kind_left_out) return true;
    if (!matrix) return false;
    if (solid[0xA4] != 'X' || (solid[0xA5] != 'W' && solid[0xA5] != 'T') || solid[0x19] > 3) return false;
    const float *low = (const float *)(solid + 0x20), *high = (const float *)(solid + 0x30);
    float size = 0.0f, dx = matrix[12] - camera[0], dy = matrix[13] - camera[1];
    for (int i = 0; i < 3; i++) size += (high[i] - low[i]) * (high[i] - low[i]);
    if (size * small_scale >= dx * dx + dy * dy) return false;
    small_left_out++;
    return true;
}

// ecx = entry, edi = its place in the list, ebx = view, [ebp-0x10] = camera position.
static void __attribute__((naked)) world_entry(void)
{
    __asm__ volatile("cmpl %0, %%ebx\n"
                     "jne 1f\n"
                     "pushl %%ecx\n"
                     "pushl -0x10(%%ebp)\n"
                     "pushl 4(%%edi)\n"
                     "pushl %%ecx\n"
                     "call %P1\n"
                     "addl $12, %%esp\n"
                     "popl %%ecx\n"
                     "testb %%al, %%al\n"
                     "je 1f\n"
                     "pushl %2\n"
                     "ret\n"
                     "1: andl $-4, %%ecx\n"
                     "movl %%ecx, %c3\n"
                     "pushl %4\n"
                     "ret\n" ::"i"(G_MAIN_VIEW), "i"(too_small), "i"(G_WORLD_NEXT), "i"(G_WORLD_MODEL), "i"(G_WORLD_DRAW));
}
#define PROFILE_SMALL G_WORLD_ENTRY  // in NFSU2_PROFILE: "off" leaves the small models out, "on" draws all

// NFSU2_FASTLIGHTS=True: the headlights on walls, props and dry ground (the
// HEADLIGHTS material) take 3 combiner steps and 3 texture stages per pixel,
// everything else in the world 1 and 1. The same light fits in 2 and 2: 2.2 to
// 2.9 ms less per frame (parked on .27, native 720p). Two places change, both
// before the game's start code hands them to D3D:
// - the pixel setup, a table of {state, value} at 0x39ad60
// - the world's vertex program at 0x3996d8 (24 instructions, no room for more).
//   The game's passes the fade with distance in v1.a and the depth in front of
//   the lamps in t2, which costs the third stage. Ours multiplies the fade into
//   v1.rgb and passes depth * 0.001 + 0.5 in v1.a: below 0.5 is behind the car,
//   no light. No other material reads v1 (checked in a trace of a whole frame).
// The wet road has a material of its own (program 0x399860) and is unchanged.
#define G_LIGHT_TABLE 0x0039AD60u
#define G_WORLD_PROGRAM 0x003996DCu  // past the header, 16 bytes per instruction
static const struct { ULONG address, stock, ours; } light_table[] = {
    { G_LIGHT_TABLE + 0x0C, 0x00000103, 0x00000102 },  // steps
    { G_LIGHT_TABLE + 0x14, 0x00001021, 0x00000021 },  // texture modes
    { G_LIGHT_TABLE + 0x2C, 0x18140A30, 0x18141530 },  // step 0 alpha: r0.a = v1.a, was t2.b
    { G_LIGHT_TABLE + 0x3C, 0x00000D15, 0x00000D05 },  // step 1: v1 = r0.a >= 0.5 ? r1 * v1 : 0
    { G_LIGHT_TABLE + 0x44, 0x00004D00, 0x00004500 },
    { G_LIGHT_TABLE + 0x7C, 0x13010C00, 0x13010E00 },  // final: r0 + v1 (at most 1), then fog
    { G_LIGHT_TABLE + 0x84, 0x00101D00, 0x00101D80 },
};
static const struct { ULONG index, stock[3], ours[3]; } light_program[] = {  // the first word is always 0
    // dp3 r9.x = r10, r10 (its paired "mov oD1.xyz = c26" goes)
    { 5, { 0x02AF401A, 0xA435486A, 0xB890E824 }, { 0x00A0001A, 0xA4354800, 0x18900FF8 } },
    // mad oD1.w = r11.w, c66.x, c66.y
    { 17, { 0x035440FF, 0x24005BFE, 0xD120285C }, { 0x009440FF, 0xB4001954, 0x30F01820 } },
    // mul oPos.xyz = r12, c64 + lit r1.y = r2.w (the "at least 0" of the fog)
    { 19, { 0x0054001A, 0xC4341800, 0x20B0E800 }, { 0x0E54001A, 0xC4341BFC, 0x90F4E800 } },
    // mad oD1.xyz = c26, -r9.y, c26
    { 20, { 0x007440AA, 0x2C001556, 0x50B01820 }, { 0x008F401A, 0x0EAB2868, 0x30F0E820 } },
    // mul oFog = r3.w, r1.y
    { 22, { 0x004000FF, 0x35FE4800, 0x20B01828 }, { 0x004000FF, 0x34AA2800, 0x10F01828 } },
};
#define COUNT(a) (sizeof(a) / sizeof(a)[0])
static bool fast_lights;

// All or nothing: the two halves only work together.
static bool speed_up_lights(void)
{
    for (ULONG i = 0; i < COUNT(light_table); i++)
        if (!matches(light_table[i].address, &light_table[i].stock, 4)) return false;
    for (ULONG i = 0; i < COUNT(light_program); i++)
        if (!matches(G_WORLD_PROGRAM + 16 * light_program[i].index + 4, light_program[i].stock, 12)) return false;
    for (ULONG i = 0; i < COUNT(light_table); i++) write_code((void *)light_table[i].address, &light_table[i].ours, 4);
    for (ULONG i = 0; i < COUNT(light_program); i++)
        write_code((void *)(G_WORLD_PROGRAM + 16 * light_program[i].index + 4), light_program[i].ours, 12);
    return true;
}

// Test only, "ae458" in NFSU2_PROFILE: "off" draws the whole world pass but
// paints only a corner of 64x36 pixels (the GPU's window clip). What is left of
// the pass's time is geometry, what is saved is painting.
#define G_WORLD_PASS_CALL 0x000AE458u
#define G_DRAW_QUEUE 0x000AD7D0u
#define G_PUSH_STATE 0x002E62E0u  // fastcall: GPU method, value
static const ULONG world_pass_call = G_WORLD_PASS_CALL;
static bool tiny_paint;
static void clip_window(ULONG w, ULONG h)
{
    void (__attribute__((fastcall)) *push)(ULONG, ULONG) = (void (__attribute__((fastcall)) *)(ULONG, ULONG))G_PUSH_STATE;
    push(0x402C0, w << 16);
    push(0x402E0, h << 16);
}

// Test only, "40358" in NFSU2_PROFILE: the game draws the world with a colour
// mask, red, green and blue without alpha. "off" writes all four channels, to
// see if the partial writes cost anything. Nothing reads the frame's alpha.
#define PROFILE_MASK 0x00040358u    // the GPU method
#define G_MASK_NOW 0x003E9AD4u      // the game's copy of the value in use
#define MASK_ALL 0x01010101u
static bool full_mask;

static void push_state(ULONG method, ULONG value)
{
    ((void (__attribute__((fastcall)) *)(ULONG, ULONG))G_PUSH_STATE)(method, value);
}

static void world_pass(void)
{
    bool tiny = tiny_paint, full = full_mask;
    if (tiny) clip_window(64, 36);
    if (full) push_state(PROFILE_MASK, MASK_ALL);
    ((void (*)(void))G_DRAW_QUEUE)();
    if (full) push_state(PROFILE_MASK, *(volatile ULONG *)G_MASK_NOW);
    if (tiny) clip_window(render_w, render_h);
}

// NFSU2_LEANPASSES=True: two full-screen detours without a visible result.
//
// 1. The lamps (street lights, car lights, neon) go into a picture of their own,
//    which is wiped before and added to the frame after: 2.7 to 4 ms per frame
//    for a few small sprites. The picture is there for the glow step 0xa9760. With
//    that step off the lamps can go straight onto the frame, because every one of
//    them is itself an addition. The full-screen add doubles the picture (texture
//    x colour x 2), so the lamps are drawn twice. The pass gets the frame's
//    memory as "its" picture and the wipe is left out. The add still runs, but
//    paints nothing (a one pixel clip, and a blend that keeps the frame): it leaves
//    states behind that the next frame counts on. One is "clamp" for all four
//    texture stages. Without it the headlights' picture repeats on the wet road, as
//    bright stripes left and right of the car (seen on .27, shown in xemu).
#define G_LIGHT_PASS_CALL 0x000AC71Bu
#define G_LIGHT_PASS 0x000AC560u
#define G_LIGHT_ADD_CALL 0x000AC6E0u  // call 0xa4100 (cdecl, 5 arguments)
#define G_LIGHT_TARGET 0x003E9E0Cu    // the pass's surface: Common, Data, ...
static bool lean_passes, lean_lamps, lean_layers;
static const ULONG light_pass_call = G_LIGHT_PASS_CALL, light_add_call = G_LIGHT_ADD_CALL;

#define BLEND_ZERO 0
#define BLEND_ONE 1
static void light_add(ULONG mode, void *texture, ULONG colour, ULONG source, ULONG destination)
{
    bool lean = lamps_on_frame;
    if (lean) clip_window(1, 1), source = BLEND_ZERO, destination = BLEND_ONE;
    ((composite_fn)G_COMPOSITE)(mode, texture, colour, source, destination);
    if (lean) clip_window(render_w, render_h);
}

static void light_pass(void)
{
    volatile ULONG *picture = (volatile ULONG *)G_LIGHT_TARGET;
    ULONG own = picture[1];
    lamps_on_frame = lean_lamps;
    if (lamps_on_frame) {
        picture[1] = ((const volatile ULONG *)G_EAGL_TARGET)[1];
        ((void (*)(void))G_LIGHT_PASS)();
    }
    ((void (*)(void))G_LIGHT_PASS)();
    picture[1] = own;
    lamps_on_frame = false;
}

// 2. The HUD function runs twice per frame, before the world and at the end, and
//    each time sets the whole frame's alpha to 0: 3.2 ms each. Nothing reads that
//    alpha when the post effects are off. (The speed blur does not either: it mixes
//    by a strength of its own, SET_BLEND_COLOR.) The call also leaves states
//    behind that the HUD needs (without it the HUD blinks), so it still runs, but
//    the GPU's window clip lets it paint a single corner pixel only.
#define G_HUD_LAYER_CALL 0x000AE6F1u
#define G_LAYER 0x000A44F0u  // cdecl: colour, source, destination, shape
static const ULONG hud_layer_call = G_HUD_LAYER_CALL;
static void hud_layer(ULONG colour, ULONG source, ULONG destination, ULONG shape)
{
    bool lean = lean_layers;
    if (lean) clip_window(1, 1);
    ((void (*)(ULONG, ULONG, ULONG, ULONG))G_LAYER)(colour, source, destination, shape);
    if (lean) clip_window(render_w, render_h);
}

// NFSU2_OVERLAP=True: before its Swap the game waits until the GPU has finished
// this very frame, so the GPU has nothing to do during the game logic and the
// sorting out of what is visible: 8 to 11 ms of every frame. Now it waits for the
// frame before instead, and the two work at the same time. The engine is made for
// it: its per-frame memory has two halves (swapped at 0x96ad0), and it waits for
// an idle GPU (0x99120) wherever it unloads or moves data the GPU reads. More than
// one frame ahead would be wrong for the same reason: only two halves.
// The price: what the pad does is seen up to a frame later.
// The CPU also needs room to work ahead. The game's command buffer holds 640 KB, less
// than one frame at the hillside road: the CPU then slept twice per frame, 9 ms in
// all, until the GPU had worked off half of it (seen with the sampler on .27).
#define PROFILE_OVERLAP 0x000AEDD6u  // the game's wait, see frame_fence()
#define G_COMMAND_BUFFER 0x000A276Au  // operand of push 0xa0000 (Direct3D_SetPushBufferSize)
#define COMMAND_BUFFER (4u << 20)
static bool want_overlap, overlap;
static ULONG last_fence;

static void profile_set(ULONG i, bool off)
{
    if (!profile_address[i]) return;  // "0" in the list: nothing changes, so its "saving" is the measurement's noise
    if (profile_address[i] == G_MODEL_CHOICE) {  // "1c6afd:N": limit N for all models, 1000 + N for plants only
        ULONG n = profile_pop[i];
        far_below = !off ? 0 : n >= 1000 ? n - 1000 : n;
        far_plants_only = n >= 1000;
        return;
    }
    if (profile_address[i] == G_WORLD_PASS_CALL) {
        tiny_paint = off;
        return;
    }
    if (profile_address[i] == PROFILE_MASK) {
        full_mask = off;
        return;
    }
    if (profile_address[i] == PROFILE_OVERLAP) {
        overlap = off;
        return;
    }
    if (profile_address[i] == G_LIGHT_PASS_CALL) {
        lean_lamps = off;
        return;
    }
    if (profile_address[i] == G_HUD_LAYER_CALL) {
        lean_layers = off;
        return;
    }
    if (profile_address[i] == PROFILE_SMALL && profile_pop[i]) {
        kind_left_out = off ? profile_pop[i] : 0;
        return;
    }
    if (profile_address[i] == PROFILE_SMALL) {
        small_scale = off ? small_scale_set : DRAW_ALL;
        return;
    }
    if (profile_address[i] == PROFILE_REACH) {
        headlight_far = off ? headlight_short : 100.0f;
        return;
    }
    unsigned char code[5] = { 0xC3, 0x90, 0x90, 0x90, 0x90 };
    ULONG length = 1;
    if (profile_pop[i] & PROFILE_SITE) {  // add esp, N (or nothing) instead of the call
        ULONG n = profile_pop[i] & 0xFF;
        if (n) code[0] = 0x83, code[1] = 0xC4, code[2] = (unsigned char)n;
        else code[0] = code[1] = code[2] = 0x90;
        length = 5;
    } else if (profile_pop[i])
        code[0] = 0xC2, code[1] = (unsigned char)profile_pop[i], code[2] = (unsigned char)(profile_pop[i] >> 8), length = 3;
    write_code((void *)profile_address[i], off ? code : profile_original[i], length);
}

// Between its turns an item is "on", except the ones that belong to an option:
// those are as the option says, so every item is measured with the rest in place.
static void profile_rest(ULONG i)
{
    ULONG a = profile_address[i];
    if (a == G_MODEL_CHOICE) {
        far_below = far_size, far_plants_only = 1;
        return;
    }
    profile_set(i, a == PROFILE_OVERLAP || a == G_LIGHT_PASS_CALL || a == G_HUD_LAYER_CALL || (a == PROFILE_SMALL && !profile_pop[i]));
}

static void profile_step(unsigned long long frame_cycles, bool racing)
{
    if (!profile_ready || !profile_count) return;
    if (!racing) {  // menus and loading: everything at rest, the block starts over
        if (profile_running) profile_running = profile_off = false, profile_rest(profile_index);
        profile_frame = 0;
        return;
    }
    ULONG i = profile_index;
    if (!profile_running) profile_running = true, profile_set(i, false);
    if (profile_frame % PROFILE_HALF >= 2) {  // the first frames after a switch are in flight
        profile_sum[i][profile_off] += (float)(long long)frame_cycles / cycles_per_ms;
        profile_n[i][profile_off]++;
    }
    if (++profile_frame % PROFILE_HALF) return;
    profile_off = !profile_off;
    profile_set(i, profile_off);
    if (profile_frame < PROFILE_HALF * 8) return;  // eight switches: back on, next function
    profile_rest(i);
    profile_frame = 0;
    profile_index = (i + 1) % profile_count;
    profile_set(profile_index, false);
    if (profile_index) return;
    profile_round++;
    for (ULONG k = 0; k < profile_count; k++) {
        if (!profile_n[k][0] || !profile_n[k][1]) continue;
        float on = profile_sum[k][0] / profile_n[k][0], off = profile_sum[k][1] / profile_n[k][1];
        // note() knows only %u and %x: the sign picks the wording.
        int saves = (int)((on - off) * 10.0f);
        ULONG on10 = (ULONG)(on * 10.0f), off10 = (ULONG)(off * 10.0f), size = (ULONG)(saves < 0 ? -saves : saves);
        note(saves < 0 ? "profile %u: %x on %u.%u off %u.%u ms (%u frames each), off costs %u.%u ms"
                       : "profile %u: %x on %u.%u off %u.%u ms (%u frames each), off saves %u.%u ms", profile_round, profile_address[k],
             on10 / 10, on10 % 10, off10 / 10, off10 % 10, profile_n[k][0], size / 10, size % 10);
        // Every round stands alone, so parking at two places gives two answers.
        profile_sum[k][0] = profile_sum[k][1] = 0.0f, profile_n[k][0] = profile_n[k][1] = 0;
    }
}

// NFSU2_COLORFILTER=True: the game's own color filter (0x9bd70, 6.4 ms at native 720p)
// without its cost. It gives every color channel a contrast curve and adds a little
// purple, all from a table the game computes (0xa3ca0). The video output has such a
// table too, three times 256 bytes, applied while the picture is sent out: the GPU has
// nothing to do for it. The places' own tints, one more full-screen layer (1.8 ms at
// the hillside road), go into the same table. Two small differences: the HUD goes
// through the table as well, and the mix between curve and original color depends on
// each channel instead of the pixel's brightness (95 % of a frame within 3 of 255).
#define G_FILTER_CALL 0x000ACA4Au  // call 0x9bd70 (cdecl: amount of purple, amount of contrast, player's view)
#define G_COLOR_FILTER 0x0009BD70u
#define G_TINT_CALL 0x000AC82Cu    // call 0xa44f0, frame = 2 * frame * color
#define G_TINT2_CALL 0x000AC969u   // the same with a second color
#define TINT_SOURCE 0x306u         // blend factors: the frame's color ...
#define TINT_DESTINATION 0x300u    // ... and the layer's
#define G_CONTRAST 0x0039D2E4u     // 4 floats: red, green, blue, the mix; without contrast
#define G_CONTRAST_FULL 0x0039D2F4u  // the value for all four with full contrast
#define G_PURPLE_NONE 0x003EA6E0u
#define G_PURPLE_FULL 0x0039D2E0u
#define G_PURPLE 0x003994CCu       // 3 floats
#define G_SET_COLOR_TABLE 0x002E9310u  // D3D's SetGammaRamp (stdcall: flags, table), takes effect with the next flip
#define CURVE_STEP 8
typedef void (*layer_fn)(ULONG color, ULONG source, ULONG destination, ULONG shape);
typedef void (__attribute__((stdcall)) *set_color_table_fn)(ULONG flags, const void *table);
static const ULONG filter_call = G_FILTER_CALL, tint_calls[2] = { G_TINT_CALL, G_TINT2_CALL };
static bool color_filter, color_sites;  // wanted; the game's calls come through here
static bool filter_seen, tint_seen, table_in_use;
static float tint[3] = { 1.0f, 1.0f, 1.0f }, contrast_now[4], purple_now[3];
static int table_key[10];
static unsigned char color_table[3][256];

static bool in_race(void);

static void tint_layer(ULONG color, ULONG source, ULONG destination, ULONG shape)
{
    if (!color_filter || !in_race() || source != TINT_SOURCE || destination != TINT_DESTINATION) {
        ((layer_fn)G_LAYER)(color, source, destination, shape);
        return;
    }
    if (filter_seen) return;  // split screen, as below
    for (int c = 0; c < 3; c++) tint[c] *= (float)(int)(color >> (16 - 8 * c) & 0xFF) * (2.0f / 255.0f);
    tint_seen = true;
}

static void filter_pass(float purple, float contrast, ULONG view)
{
    (void)view;  // split screen: the second view gets the first one's colors
    if (!color_filter || filter_seen) return;
    filter_seen = true;
    const volatile float *curve = (const volatile float *)G_CONTRAST, *add = (const volatile float *)G_PURPLE;
    float full = *(const volatile float *)G_CONTRAST_FULL, none = *(const volatile float *)G_PURPLE_NONE;
    float amount = none + (*(const volatile float *)G_PURPLE_FULL - none) * purple;
    for (int i = 0; i < 4; i++) contrast_now[i] = curve[i] + (full - curve[i]) * contrast;
    for (int c = 0; c < 3; c++) purple_now[c] = (float)(int)(amount * add[c] * 255.0f) * (1.0f / 255.0f);
}

// The game's curve (0xa3ca0): darker below the middle, brighter above, none at k = 0.5.
static float curve(float x, float k)
{
    float g = (1.0f / k - 2.0f) * (1.0f - 2.0f * x);
    return x < 0.5f ? x / (g + 1.0f) : (g - x) / (g - 1.0f);
}

static float filtered(float x, int c)
{
    x *= tint[c];
    if (x > 1.0f) x = 1.0f;
    if (filter_seen) {
        // The game keeps the curves in a texture of 64 steps, which reads half a step low.
        float at = x > 1.0f / 128.0f ? x - 1.0f / 128.0f : 0.0f, mix = curve(at, contrast_now[3]);
        x = mix * x + (1.0f - mix) * curve(at, contrast_now[c]) + purple_now[c];
    }
    return x > 1.0f ? 1.0f : x;
}

// Before every Swap: this frame's tints and filter go into the table shown with it.
static void update_color_table(void)
{
    bool wanted = filter_seen || tint_seen;
    if (wanted) {
        int key[10];
        for (int i = 0; i < 4; i++) key[i] = filter_seen ? (int)(contrast_now[i] * 2048.0f) : 0;
        for (int c = 0; c < 3; c++) key[4 + c] = filter_seen ? (int)(purple_now[c] * 1024.0f) : 0, key[7 + c] = (int)(tint[c] * 1024.0f);
        bool same = table_in_use;
        for (int i = 0; i < 10; i++) same = same && key[i] == table_key[i], table_key[i] = key[i];
        for (int c = 0; c < 3 && !same; c++) {
            float from = filtered(0.0f, c);
            for (int i = 0; i < 256; i += CURVE_STEP) {
                float to = filtered((float)(i + CURVE_STEP) * (1.0f / 255.0f), c), step = (to - from) * (1.0f / CURVE_STEP);
                for (int k = 0; k < CURVE_STEP; k++) color_table[c][i + k] = (unsigned char)(int)((from + step * (float)k) * 255.0f + 0.5f);
                from = to;
            }
        }
        if (!same) ((set_color_table_fn)G_SET_COLOR_TABLE)(0, color_table);
    } else if (table_in_use) {  // menus, movies: colors as they are
        for (int i = 0; i < 256; i++) color_table[0][i] = color_table[1][i] = color_table[2][i] = (unsigned char)i;
        ((set_color_table_fn)G_SET_COLOR_TABLE)(0, color_table);
    }
    table_in_use = wanted;
    filter_seen = tint_seen = false;
    tint[0] = tint[1] = tint[2] = 1.0f;
}

// Test only: NFSU2_SAMPLER=True (needs NFSU2_TIMING), a CPU profiler. The clock
// interrupt (every millisecond) first comes through here and notes what it
// interrupted: address, thread, the callers by frame pointer, the first code
// addresses on the stack (for functions without a frame) and whether the GPU was
// busy. In races and free roam only, appended to nfe-cpu.bin with every timing line.
#define SAMPLE_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\nfe-cpu.bin"
#define SAMPLE_WORDS 16
#define SAMPLE_CALLERS 3   // first word of the callers
#define SAMPLE_STACK 11    // first word of the stack's code addresses
#define SAMPLES 4096
#define G_CODE_END 0x00340000u
#define PGRAPH_STATUS (*(volatile ULONG *)0xFD400700)  // bit 0: busy, 3: front end, 27: back end
static bool want_sampler;
static ULONG (*samples)[SAMPLE_WORDS];
static volatile ULONG samples_in, samples_out, samples_lost, sampling_left;
static ULONG presents;
static ULONG __attribute__((used)) clock_isr;

// saved: edi esi ebp esp ebx edx ecx eax, then the interrupt's eip, cs, eflags.
static void __attribute__((used)) take_sample(const ULONG *saved)
{
    if (!sampling_left) return;
    sampling_left--;  // runs dry when the title stops showing frames
    if (samples_in - samples_out >= SAMPLES) {
        samples_lost++;
        return;
    }
    ULONG *s = samples[samples_in % SAMPLES], base, limit, thread, gpu = PGRAPH_STATUS;
    UCHAR irql;
    __asm__ volatile("movl %%fs:4, %0" : "=r"(base));
    __asm__ volatile("movl %%fs:8, %0" : "=r"(limit));
    __asm__ volatile("movl %%fs:0x28, %0" : "=r"(thread));
    __asm__ volatile("movb %%fs:0x24, %0" : "=q"(irql));
    s[0] = saved[8], s[1] = thread;
    s[2] = (profile_index & 15) | (ULONG)profile_off << 4 | (gpu & 1) << 5 | (gpu >> 3 & 1) << 6 | (gpu >> 27 & 1) << 7 |
           (irql & 3u) << 8 | presents << 16;
    for (ULONG i = SAMPLE_CALLERS; i < SAMPLE_WORDS; i++) s[i] = 0;
    ULONG stack = (ULONG)(saved + 11);
    if (irql < DISPATCH_LEVEL && stack >= limit && stack < base) {  // a thread on its own stack
        ULONG frame = saved[2], low = stack;
        for (ULONG i = SAMPLE_CALLERS; i < SAMPLE_STACK && frame >= low && frame < base - 8 && !(frame & 3); i++) {
            s[i] = ((const ULONG *)frame)[1];
            low = frame + 4;
            frame = *(const ULONG *)frame;
        }
        for (ULONG i = SAMPLE_STACK, at = stack; i < SAMPLE_WORDS && at < base && at < stack + 160; at += 4) {
            ULONG value = *(const ULONG *)at;
            if (value >= 0x11000 && value < G_CODE_END) s[i++] = value;
        }
    }
    samples_in++;
}

static void __attribute__((naked)) clock_entry(void)
{
    __asm__ volatile("pushal\n"
                     "cld\n"
                     "pushl %%esp\n"
                     "call %P0\n"
                     "addl $4, %%esp\n"
                     "popal\n"
                     "jmp *%1\n" ::"i"(take_sample), "m"(clock_isr));
}

static void install_sampler(void)
{
    if (clock_isr) return;
    KIRQL irql;
    ULONG vector = HalGetInterruptVector(0, &irql);
    struct __attribute__((packed)) { USHORT limit; ULONG base; } table;
    __asm__ volatile("sidt %0" : "=m"(table));
    if (vector * 8 + 7 > table.limit) return;
    const ULONG *gate = (const ULONG *)(table.base + vector * 8);
    ULONG handler = (gate[0] & 0xFFFF) | (gate[1] & 0xFFFF0000), ours = (ULONG)clock_entry;
    samples = MmAllocateSystemMemory(SAMPLES * SAMPLE_WORDS * 4, PAGE_READWRITE);
    if (handler < 0x80000000u || !samples) return;
    clock_isr = handler;
    const ULONG changed[2] = { (gate[0] & 0xFFFF0000) | (ours & 0xFFFF), (gate[1] & 0xFFFF) | (ours & 0xFFFF0000) };
    write_code((void *)gate, changed, 8);
    note("NFSU2: CPU sampler on interrupt %x, before %x", vector, handler);
}

static void write_samples(ULONG t, ULONG frame, ULONG before, ULONG wait)
{
    ULONG from = samples_out, to = samples_in;
    const ULONG header[SAMPLE_WORDS] = { 0xFFFFFFFF, 1, t, to - from, samples_lost, frame, before, wait, camera_seen[0], camera_seen[1],
                                         camera_seen[2], (ULONG)cycles_per_ms, timing_count, presents, profile_round, 0 };
    HANDLE file = open_append(SAMPLE_FILE);
    if (file) {
        append(file, header, sizeof header);
        while (from != to) {  // the ring's end splits it in two
            ULONG at = from % SAMPLES, n = to - from;
            if (n > SAMPLES - at) n = SAMPLES - at;
            append(file, samples[at], n * sizeof samples[0]);
            from += n;
        }
        NtClose(file);
    }
    samples_out = to, samples_lost = 0;
}

// Replaces the Swaps that show a frame (stdcall, flags, result in eax). The stretch
// goes into D3D's own back buffer object, which stays the target through
// Present (D3D then moves it to the new back buffer and makes the GPU wait
// for the flip); EAGL's target is set again afterwards.
static ULONG site_count[SWAP_SITES + 1], frames_last;

// Before its Swap the game waits for a fence placed after the frame's last draw
// (0xaedd6), so the wait for the GPU is here and not in Present. Timed with
// NFSU2_TIMING, changed by NFSU2_OVERLAP.
#define G_FENCE_CALL 0x000AEDD6u
#define G_BLOCK_ON_FENCE 0x002E9530u
#define G_LIVE_INTERVAL 0x002F76FCu  // D3D's present interval in use
static const ULONG fence_call[1] = { G_FENCE_CALL };

// The game sets two refreshes per frame for its races only together with its anti-aliasing,
// which is off here: a race would run at up to 60 fps where there is little to draw, and at
// 30 or 20 elsewhere. While racing this value is set before every Swap instead: an even
// 30 fps, or 0 to leave the game's (NFSU2_60FPS). The menus keep theirs.
// NFSU2_NOVSYNC=True (test only): every frame at once, to measure the real frame time.
#define INTERVAL_TWO 2u
#define INTERVAL_NOW 0x80000000u
static ULONG race_interval, game_interval;
static bool interval_ours;
static bool in_race(void) { return *(volatile ULONG *)G_GAMEFLOW == GAMEFLOW_RACING; }

static void set_race_interval(void)
{
    volatile ULONG *live = (volatile ULONG *)G_LIVE_INTERVAL;
    if (in_race() && race_interval) {
        if (*live != race_interval) game_interval = *live, *live = race_interval;
        interval_ours = true;
    } else if (interval_ours) {
        if (*live == race_interval) *live = game_interval;
        interval_ours = false;
    }
}

// Which frame is on the screen, and since when. D3D counts Swaps and flips alike, so frame
// n is the one shown when n flips are done. D3D's vertical blank handler comes through here
// after its flips (a DPC: no floating point).
#define G_VBLANK_HOOK 0x002F1E4Eu  // mov eax, [esi+0x190]: the title's callback; esi = D3D's miniport
#define FLIPS_DONE (0x1BC / 4)
static const unsigned char vblank_stock[6] = { 0x8B, 0x86, 0x90, 0x01, 0x00, 0x00 };
static volatile ULONG shown;             // the frame on the screen
static volatile ULONGLONG shown_at[8];   // when each one came on, by its number
static ULONGLONG started_at[8];          // when the CPU began it: just before the pads are read
static ULONG tick;                       // of the performance counter, per ms
// For the log: how many refreshes each frame stayed on, and the time from the pads to the screen.
static ULONG refreshes, stayed[5], delay_sum, delay_max, delay_count;

static void __attribute__((used)) vertical_blank(const ULONG *miniport)
{
    ULONG now_shown = miniport[FLIPS_DONE];
    refreshes++;
    if (now_shown == shown) return;
    ULONGLONG now = KeQueryPerformanceCounter();
    for (ULONG n = shown + 1; n != now_shown && now_shown - n < 8; n++) shown_at[n % 8] = now;
    shown_at[now_shown % 8] = now;
    ULONG delay = (ULONG)(now - started_at[now_shown % 8]);
    if (delay < 1000 * tick) delay_sum += delay, delay_count++, delay_max = delay > delay_max ? delay : delay_max;
    stayed[refreshes < 5 ? refreshes - 1 : 4]++;
    refreshes = 0;
    shown = now_shown;
}

static __attribute__((naked, used)) void vblank_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushl %%esi\n"
                     "call %P0\n"
                     "addl $4, %%esp\n"
                     "popal\n"
                     "movl 0x190(%%esi), %%eax\n"
                     "ret\n" ::"i"(vertical_blank));
}

// With a third buffer finished frames could wait for their turn, and the pad would be felt
// a frame later than with two. So the CPU waits here, after Swap n and before the pads are
// read for frame n + 1, until frame n - 2 has been on the screen for HOLD_MS. In a race
// frame n + 1 follows it by 3 x 33 ms, so the pad's way to the screen takes 75 ms: as long
// as with two buffers in an ordinary scene. A frame still has 40 ms to spare. At 60 fps
// everything is half as long. Outside of races the game waits for the GPU after every frame
// (no overlap): there it is frame n - 1, without a hold.
#define HOLD_MS 25
#define HOLD_LIMIT_MS 100  // no frame takes that long: D3D's two counts are out of step
static ULONG out_of_step;
static unsigned long long timing_hold;

static void sleep_ms(ULONG ms)
{
    LARGE_INTEGER delay = { .QuadPart = -10000ll * ms };
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

static void hold_back(ULONG swaps)
{
    bool ahead = overlap && in_race();
    ULONG wait_for = swaps - (ahead ? 2 : 1) - out_of_step;
    ULONG hold = !ahead || race_interval == INTERVAL_NOW ? 0 : race_interval == INTERVAL_TWO ? HOLD_MS * tick : HOLD_MS * tick / 2;
    ULONGLONG start = KeQueryPerformanceCounter();
    for (;;) {
        ULONGLONG now = KeQueryPerformanceCounter();
        LONG since = (LONG)(shown - wait_for), left = 0;
        if (since > 2 || (since < 0 && now - start > HOLD_LIMIT_MS * tick)) {
            out_of_step = swaps - 1 - shown;
            return;
        }
        if (since >= 0) {
            if (hold) left = (LONG)(shown_at[wait_for % 8] + hold - now);
            if (left <= 0) return;
        }
        if (since < 0 || left > (LONG)(tick + tick / 2)) sleep_ms(1);
        else __asm__ volatile("pause");
    }
}

typedef void (__attribute__((stdcall)) *fence_fn)(ULONG fence);
// Test only: NFSU2_STEPS=True, a stopwatch for the frame's drawing steps. Each of
// these calls first goes through a small thunk that waits until the GPU has
// finished everything so far, so the time up to the next one belongs to this
// step (and the code after it that has no entry here). Every STEP_FRAMES frames
// in a race or free roam, per step: all of its time, the part the CPU only
// waited, and calls per frame. CPU and GPU no longer overlap, so the frame gets
// longer; a step's GPU time is between the two numbers.
#define G_INSERT_FENCE 0x002E9720u
#define STEP_FRAMES 128
static const ULONG step_site[] = {
    0xAE00D, 0xAE01E, 0xAE02A, 0xAE03B, 0xAE0AE, 0xAE0BD, 0xAE0E7, 0xAE104, 0xAE18D, 0xAE19E,
    0xAE1A3, 0xAE1FB, 0xAE20D, 0xAE255, 0xAE26A, 0xAE274, 0xAE279, 0xAE2A6, 0xAE2B2, 0xAE2E3,
    0xAE328, 0xAE335, 0xAE33A, 0xAE397, 0xAE3BA, 0xAE3C5, 0xAE3FB, 0xAE403, 0xAE41A, 0xAE445,
    0xAE44D, 0xAE453, 0xAE458, 0xAE46A, 0xAE470, 0xAE478, 0xAE480, 0xAE4BC, 0xAE4FA, 0xAE526,
    0xAE543, 0xAE54E, 0xAE558, 0xAC575, 0xAC584, 0xAC5E7, 0xAC610, 0xAC65B, 0xAC66B, 0xAC673,
    0xAC68D, 0xAC6B2, 0xAC6CE, 0xAC6E0, 0xAC6FB, 0xAC75B, 0xACA4A, 0xACA56, 0xAEBF8, 0xAE6BB,
    0xAE6F1, 0xAE83B, 0xAE97D, 0xAEAE0, 0xAEAEA, 0xAEB15, 0xAEB9B,
};
#define STEPS (sizeof step_site / sizeof step_site[0])
#define STEP_END STEPS  // from the frame's last draw to the next frame's first step: Swap and game logic
static unsigned char step_thunk[STEPS][20];
static unsigned long long step_all[STEPS + 1], step_wait[STEPS + 1], step_start;
static ULONG step_calls[STEPS + 1], step_last = STEP_END + 1;
static bool want_steps;

static void __attribute__((used)) step_mark(ULONG step)
{
    if (*(volatile ULONG *)G_GAMEFLOW != GAMEFLOW_RACING) {
        step_last = STEP_END + 1;
        return;
    }
    unsigned long long before = cycles();
    ((fence_fn)G_BLOCK_ON_FENCE)(((ULONG (*)(void))G_INSERT_FENCE)());
    unsigned long long now = cycles();
    if (step_last <= STEP_END) step_all[step_last] += now - step_start, step_wait[step_last] += now - before;
    step_calls[step]++;
    step_last = step;
    if (step == STEP_END && step_calls[STEP_END] == STEP_FRAMES) {
        float per_hundredth = cycles_per_ms / 100.0f * STEP_FRAMES;
        for (ULONG i = 0; i <= STEP_END; i++) {
            ULONG all = (ULONG)((float)(long long)step_all[i] / per_hundredth), wait = (ULONG)((float)(long long)step_wait[i] / per_hundredth);
            if (step_calls[i])
                note("step %x: %u us, waited %u us, %u calls in %u frames", i == STEP_END ? 0 : step_site[i], all * 10, wait * 10,
                     step_calls[i], STEP_FRAMES);
            step_all[i] = step_wait[i] = 0, step_calls[i] = 0;
        }
        now = cycles();
    }
    step_start = now;
}

// pushal ; push step ; call step_mark ; add esp, 4 ; popal ; jmp to the call's target
static void install_steps(void)
{
    for (ULONG i = 0; i < STEPS; i++) {
        ULONG site = step_site[i], thunk = (ULONG)step_thunk[i];
        if (!matches(site, "\xE8", 1)) continue;
        ULONG target = site + 5 + *(const ULONG *)(site + 1);
        unsigned char *c = step_thunk[i];
        c[0] = 0x60, c[1] = 0x68, *(ULONG *)(c + 2) = i;
        c[6] = 0xE8, *(ULONG *)(c + 7) = (ULONG)step_mark - (thunk + 11);
        c[11] = 0x83, c[12] = 0xC4, c[13] = 0x04, c[14] = 0x61;
        c[15] = 0xE9, *(ULONG *)(c + 16) = target - (thunk + 20);
        ULONG to = thunk - (site + 5);
        write_code((void *)(site + 1), &to, 4);
    }
    step_last = STEP_END + 1;
    note("NFSU2: stopwatch on %u steps", (ULONG)STEPS);
}

static unsigned long long timing_fence, timing_before, timing_inside;  // the last: spent in the Swap before
// Single frames under 32, 32-35, 35-48, 48-52 and over 52 ms: an average hides steps.
static ULONG timing_spread[5];
static void __attribute__((stdcall)) frame_fence(ULONG fence)
{
    if (want_steps) step_mark(STEP_END);
    unsigned long long start = cycles();
    if (timing_last) timing_before += start - timing_last;
    bool ahead = overlap && last_fence && *(volatile ULONG *)G_GAMEFLOW == GAMEFLOW_RACING;
    ((fence_fn)G_BLOCK_ON_FENCE)(ahead ? last_fence : fence);
    last_fence = fence;
    timing_fence += cycles() - start;
}

static ULONG __attribute__((stdcall)) present_frame(ULONG flags)
{
    bool main_loop = (ULONG)__builtin_return_address(0) == swap_calls[0] + 5;
    if (want_timing) {
        ULONG from = (ULONG)__builtin_return_address(0) - 5, i = 0;
        while (i < SWAP_SITES && swap_calls[i] != from) i++;
        site_count[i]++;
    }
    static const struct { ULONG x, y, w, h; float min_z, max_z; } viewport = { 0, 0, OUT_W, OUT_H, 0.0f, 1.0f };
    unsigned long long start = cycles();
    if (scaler_ready) {
        void *back = *(void **)(*(ULONG *)G_DEVICE + 0x1A14);  // GetBackBuffer(0) without the AddRef
        const ULONG *target = (const ULONG *)G_EAGL_TARGET;    // Common, Data, Lock, Format, Size
        ((texture_header_fn)G_TEXTURE_HEADER)(render_w, render_h, 1, 0, FORMAT_X8R8G8B8, 0, frame_texture, target[1],
                                              ((target[4] >> 24) + 1) * 64);
        for (unsigned i = 0; i < sizeof stretch_states / sizeof stretch_states[0]; i++)
            ((set_state_fn)G_SET_STATE)(stretch_states[i][0], stretch_states[i][1]);
        ((set_render_target_fn)G_SET_RENDER_TARGET)(back, NULL);
        ((set_viewport_fn)G_SET_VIEWPORT)(&viewport);
        // Mode 0 is texture x colour x 2: half grey gives the frame as it is.
        ((composite_fn)G_COMPOSITE)(0, frame_texture, 0x80808080, 1, 0);  // ONE, ZERO: plain copy
    }
    set_race_interval();
    if (color_sites) update_color_table();
    unsigned long long submitted = cycles();
    ULONG swaps = ((swap_fn)G_SWAP)(flags);  // D3D's count of them
    if (scaler_ready) ((set_render_target_fn)G_SET_RENDER_TARGET)((void *)G_EAGL_TARGET, (void *)G_EAGL_DEPTH);
    follow_flip();
    unsigned long long swapped = cycles();
    if (want_timing) {
        if (timing_last) {
            unsigned long long frame = start - timing_last + timing_inside;
            bool racing = *(volatile ULONG *)G_GAMEFLOW == GAMEFLOW_RACING;
            profile_step(frame, racing);
            presents++;
            if (samples) sampling_left = racing ? 200 : 0;
            timing_frame += frame;
            if (frame > timing_max) timing_max = frame;
            if (frame > slow_frame_cycles) timing_slow++;
            float frame_ms = (float)(long long)frame / cycles_per_ms;
            timing_spread[frame_ms < 32.0f ? 0 : frame_ms < 35.0f ? 1 : frame_ms < 48.0f ? 2 : frame_ms < 52.0f ? 3 : 4]++;
            timing_stretch += submitted - start;
            timing_steps += *(volatile float *)G_GAME_STEP;
            timing_wait += swapped - submitted;
            // Writing the log gives the GPU a head start: right after a switch, where the
            // profiler leaves two frames out anyway.
            if (++timing_count >= TIMING_WINDOW && (!profile_running || profile_frame % PROFILE_HALF == 0)) {
                ULONG frames = *(volatile ULONG *)0x3EA5E8;  // the game's frame counter
                // CPU speed from the performance counter, so ms are right at any clock.
                ULONGLONG perf = KeQueryPerformanceCounter();
                float freq = (float)(long long)KeQueryPerformanceFrequency();
                ULONG speed = timing_line ? (ULONG)(timing_steps * 1000.0f * freq / (float)(long long)(perf - timing_line)) : 0;
                timing_line = perf;
                if (timing_perf && perf > timing_perf) {
                    float ms = (float)(long long)(perf - timing_perf) * 1000.0f / freq;
                    if (ms > 1.0f) cycles_per_ms = (float)(long long)timing_frame / ms;
                }
                slow_frame_cycles = (unsigned long long)(long long)(cycles_per_ms * 40.0f);
                ULONG state = *(volatile ULONG *)G_GAMEFLOW;
                if (state == GAMEFLOW_RACING && timing_state != GAMEFLOW_RACING) race_start_perf = perf;
                timing_state = state;
                ULONG t = state == GAMEFLOW_RACING ? (ULONG)((float)(long long)(perf - race_start_perf) * 10.0f / freq) : 0;
                float per_tenth = cycles_per_ms / 10.0f;
                ULONG avg = (ULONG)((float)(long long)timing_frame / timing_count / per_tenth),
                      wait = (ULONG)((float)(long long)timing_wait / timing_count / per_tenth),
                      slowest = (ULONG)((float)(long long)timing_max / cycles_per_ms);
                note("t %u.%u s state %u: frame %u.%u ms, present wait %u.%u, slowest %u ms, %u over 40 ms; game frames %u",
                     t / 10, t % 10, state, avg / 10, avg % 10, wait / 10, wait % 10, slowest, timing_slow,
                     frames - frames_last);
                ULONG before = (ULONG)((float)(long long)timing_before / timing_count / per_tenth),
                      fence = (ULONG)((float)(long long)timing_fence / timing_count / per_tenth);
                ULONG hold = (ULONG)((float)(long long)timing_hold / timing_count / per_tenth);
                note("  cpu before fence %u.%u, fence wait %u.%u, held back %u.%u; frames <32 %u, 32-35 %u, 35-48 %u, 48-52 %u, >52 %u; interval %x",
                     before / 10, before % 10, fence / 10, fence % 10, hold / 10, hold % 10, timing_spread[0], timing_spread[1], timing_spread[2],
                     timing_spread[3], timing_spread[4], *(volatile ULONG *)G_LIVE_INTERVAL);
                ULONG delay = delay_count ? delay_sum * 10 / delay_count / tick : 0, longest = delay_max * 10 / tick;
                note("  shown for 1/2/3/4/more refreshes: %u/%u/%u/%u/%u frames; pads to screen %u.%u ms, at most %u.%u; out of step %u",
                     stayed[0], stayed[1], stayed[2], stayed[3], stayed[4], delay / 10, delay % 10, longest / 10, longest % 10, out_of_step);
                for (int k = 0; k < 5; k++) stayed[k] = 0;
                delay_sum = delay_max = delay_count = 0;
                note("  game time %u.%u percent of real time, camera at %x %x", speed / 10, speed % 10,
                     (ULONG)(int)((const volatile float *)camera_seen)[0], (ULONG)(int)((const volatile float *)camera_seen)[1]);
                PERF_WINDOW load;
                if (perf_plugin && perf_plugin->window(0, &load))
                    note("  last second: CPU %u.%u, GPU %u.%u percent (front end %u.%u, back end %u.%u)",
                         (ULONG)load.cpu / 10, (ULONG)load.cpu % 10, (ULONG)load.gpu / 10, (ULONG)load.gpu % 10,
                         (ULONG)load.gpu_front / 10, (ULONG)load.gpu_front % 10, (ULONG)load.gpu_back / 10, (ULONG)load.gpu_back % 10);
                if (min_pixels) note("  small models left out per frame: %u", small_left_out / timing_count);
                if (samples && (state == GAMEFLOW_RACING || samples_in != samples_out)) write_samples(t, avg, before, fence);
                small_left_out = 0;
                for (int k = 0; k < 5; k++) timing_spread[k] = 0;
                timing_fence = timing_before = timing_hold = 0;
                timing_perf = three ? perf : KeQueryPerformanceCounter();  // see timing_inside
                timing_slow = 0;
                timing_max = 0;
                timing_steps = 0.0f;
                frames_last = frames;
                for (int k = 0; k <= SWAP_SITES; k++) site_count[k] = 0;
                timing_frame = timing_wait = timing_stretch = 0;
                timing_count = 0;
            }
        }
    }
    unsigned long long logged = cycles();
    if (three && main_loop) hold_back(swaps);
    timing_last = cycles();
    timing_hold += timing_last - logged;
    // The hold swallows the time the log took; without one that time belongs to no frame.
    timing_inside = timing_last - start - (three ? 0 : logged - swapped);
    started_at[(swaps + 1) % 8] = KeQueryPerformanceCounter();
    return swaps;
}

// call rel32 at address: from stock_target to ours.
static bool call_matches(ULONG address, ULONG target)
{
    unsigned char call[5] = { 0xE8 };
    ULONG displacement = target - (address + 5);
    for (int i = 0; i < 4; i++) call[1 + i] = (unsigned char)(displacement >> (8 * i));
    return matches(address, call, 5);
}

static void retarget_call(ULONG address, ULONG stock_target, const void *ours)
{
    unsigned char stock[5] = { 0xE8 }, call[5] = { 0xE8 };
    ULONG from = stock_target - (address + 5), to = (ULONG)ours - (address + 5);
    for (int i = 0; i < 4; i++) {
        stock[1 + i] = (unsigned char)(from >> (8 * i));
        call[1 + i] = (unsigned char)(to >> (8 * i));
    }
    patch(address, stock, call, 5);
}

static bool calls_match(const ULONG *sites, int count, ULONG target)
{
    for (int i = 0; i < count; i++)
        if (!call_matches(sites[i], target)) return false;
    return true;
}

static bool swap_sites_match(void)
{
    return call_matches(G_CREATE_CALL, G_CREATE_DEVICE) && call_matches(G_RESET_CALL, G_RESET) &&
           calls_match(swap_calls, SWAP_SITES, G_SWAP) && calls_match(movie_resets, 3, G_RESET) &&
           matches(G_FLIP_MIRROR, &flip_jne, 1) && matches(G_MOVIE_WIDTH, &movie_width, 4) &&
           matches(G_MOVIE_HEIGHT, &movie_height, 4) && calls_match(back_buffer_calls, 9, G_GET_BACK_BUFFER) &&
           calls_match(depth_calls, 5, G_GET_DEPTH) && calls_match(tile_calls, 2, G_GAME_TILES) &&
           matches(G_VBLANK_HOOK, vblank_stock, sizeof vblank_stock);
}

static void install_swap(void)
{
    for (int i = 0; i < SWAP_SITES; i++) retarget_call(swap_calls[i], G_SWAP, present_frame);
    patch(G_FLIP_MIRROR, &flip_jne, &flip_jmp, 1);
    if (render_w == OUT_W && !third_buffer) return;
    retarget_call(G_CREATE_CALL, G_CREATE_DEVICE, create_device_entry);
    retarget_call(G_RESET_CALL, G_RESET, reset_entry);
    for (int i = 0; i < 2; i++) retarget_call(tile_calls[i], G_GAME_TILES, set_tiles);
    if (render_w == OUT_W) return;
    for (int i = 0; i < 9; i++) retarget_call(back_buffer_calls[i], G_GET_BACK_BUFFER, eagl_back_buffer);
    for (int i = 0; i < 5; i++) retarget_call(depth_calls[i], G_GET_DEPTH, eagl_depth);
    for (int i = 0; i < 3; i++) retarget_call(movie_resets[i], G_RESET, movie_reset_entry);
    patch(G_MOVIE_WIDTH, &movie_width, &render_w, 4);
    patch(G_MOVIE_HEIGHT, &movie_height, &render_h, 4);
}

static bool hud_sites_match(void)
{
    for (int i = 0; i < 4; i++)
        if (!matches(hud_y_sites[i], &hud_y_stock, 4)) return false;
    return call_matches(G_MIRROR_QUAD_CALL, G_QUAD_DRAW) && matches(G_ARROW_TILT_READ, &stock_arrow_tilt, 4) &&
           call_matches(G_LIGHT_WIPE_CALL, G_SPRITE_QUAD);
}

static ULONG total_pages(void)
{
    MM_STATISTICS statistics = { .Length = sizeof statistics };
    return NT_SUCCESS(MmQueryStatistics(&statistics)) ? statistics.TotalPhysicalPages : 0;
}

static void apply_nfsu2(void)
{
    ULONG pages = total_pages();
    if (pages <= 0x4000) {
        note("NFSU2: %u MB RAM, 720p needs 128 MB; not patched", pages >> 8);
        return;
    }

    static const ULONG size_480[2] = { 640, 480 };
    const ULONG size_render[2] = { render_w, render_h };
    static const ULONG aa_on = 1, aa_off = 0;
    // The front end turns AA back on (2x wide target, 2x fill): it stays off.
    static const unsigned char fe_aa_je[6] = { 0x0F, 0x84, 0xED, 0x00, 0x00, 0x00 }, fe_aa_nops[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    static const unsigned char je[2] = { 0x74, 0x07 }, nops[2] = { 0x90, 0x90 };
    static const ULONG flags_ws = 0x10, flags_720p = 0x50;  // WIDESCREEN -> PROGRESSIVE|WIDESCREEN
    static const unsigned char pool_flag[10] = { 0xC7, 0x05, 0x78, 0x43, 0x3E, 0x00, 0x01, 0x00, 0x00, 0x00 };

    // Check every site first, so it is all or nothing.
    if (!matches(G_WIDTH, size_480, 8) || !matches(G_AA, &aa_on, 4) || !matches(G_PRESENT_JE, je, 2) ||
        !matches(G_PRESENT_FLAGS, &flags_ws, 4) || !matches(G_FE_AA_ON, fe_aa_je, 6) || !matches(G_POOL_DONE, pool_flag, sizeof pool_flag) || !hud_sites_match() ||
        !matches(G_FOV, fov_stock, sizeof fov_stock) || !matches(G_QUAD_DRAW, quad_prologue, sizeof quad_prologue) ||
        !matches(G_FE_OBJECT, object_prologue, sizeof object_prologue) ||
        !matches(G_2D_WIDTH_READ, &stock_width_global, 4) || !matches(G_2D_HEIGHT_READ, &stock_height_global, 4) || !blur_sites_match() || !drop_sites_match() ||
        !swap_sites_match()) {
        note("NFSU2: unknown version (bytes differ), not patched");
        return;
    }

    set_clamp(highest_page);
    patch(G_WIDTH, size_480, size_render, 8);
    patch(G_AA, &aa_on, &aa_off, 4);
    patch(G_FE_AA_ON, fe_aa_je, fe_aa_nops, 6);
    patch(G_PRESENT_JE, je, nops, 2);
    patch(G_PRESENT_FLAGS, &flags_ws, &flags_720p, 4);
    patch(G_FOV, fov_stock, fov_wide, sizeof fov_wide);  // 720p is 16:9
    ULONG hud_y_ours = (ULONG)&hud_yscale;
    for (int i = 0; i < 4; i++) patch(hud_y_sites[i], &hud_y_stock, &hud_y_ours, 4);
    patch_blur();
    patch_drops();
    ULONG width_ours = (ULONG)&layout_size[0], height_ours = (ULONG)&layout_size[1];
    patch(G_2D_WIDTH_READ, &stock_width_global, &width_ours, 4);
    patch(G_2D_HEIGHT_READ, &stock_height_global, &height_ours, 4);
    install_swap();
    if (third_buffer || want_timing) hook(G_VBLANK_HOOK, vblank_stock, vblank_entry, CALL);
    hook(G_QUAD_DRAW, quad_prologue, quad_draw_entry, JUMP);
    hook(G_FE_OBJECT, object_prologue, fe_object_entry, JUMP);
    retarget_call(G_MIRROR_QUAD_CALL, G_QUAD_DRAW, mirror_quad);
    retarget_call(G_LIGHT_WIPE_CALL, G_SPRITE_QUAD, light_wipe);
    ULONG arrow_ours = (ULONG)&arrow_tilt;
    patch(G_ARROW_TILT_READ, &stock_arrow_tilt, &arrow_ours, 4);
    note("GPS arrow tilt %u/100 at %x", (ULONG)(arrow_tilt * 100.0f), (ULONG)&arrow_tilt);
    note("HUD push x/down/up at %x/%x/%x", (ULONG)&hud_push_x, (ULONG)&hud_push_down, (ULONG)&hud_push_up);

    unsigned char call[10];
    ULONG displacement = (ULONG)pool_created_entry - (G_POOL_DONE + 5);
    call[0] = 0xE8;
    for (int i = 0; i < 4; i++) call[1 + i] = (unsigned char)(displacement >> (8 * i));
    for (int i = 5; i < 10; i++) call[i] = 0x90;
    patch(G_POOL_DONE, pool_flag, call, sizeof call);

    note("NFSU2: %ux%u, AA off, clamp %x (RAM %u MB)", render_w, render_h, highest_page, pages >> 8);
}

static bool want_60fps, no_speed_blur, no_postfx, no_tire_smoke;
// Test only: NFSU2_SKIP = list of game functions (hex, "addr" or "addr:N" for
// ret N) that return at once, to measure what each render pass costs. Only
// a function starting with push ebx / push ebp (its stock first byte) is changed.
#define SKIP_MAX 16
static ULONG skip_address[SKIP_MAX], skip_pop[SKIP_MAX], skip_count;
// A list of "addr" / "addr:N" in hex (N decimal), to the end of the line.
static ULONG parse_list(const char *value, ULONG *address, ULONG *pop, ULONG max)
{
    ULONG count = 0;
    while (*value && *value != '\n' && count < max) {
        while (*value == ' ' || *value == ',' || *value == '\t') value++;
        if (value[0] == '0' && (value[1] == 'x' || value[1] == 'X')) value += 2;
        ULONG a = 0, n = 0, digits = 0;
        for (;; value++, digits++) {
            char c = ini_upper(*value);
            if (c >= '0' && c <= '9') a = a * 16 + (ULONG)(c - '0');
            else if (c >= 'A' && c <= 'F') a = a * 16 + (ULONG)(c - 'A' + 10);
            else break;
        }
        bool site = *value == '@';
        if (*value == ':' || site)
            for (value++; *value >= '0' && *value <= '9'; value++) n = n * 10 + (ULONG)(*value - '0');
        if (!digits) break;
        address[count] = a, pop[count++] = n | (site ? PROFILE_SITE : 0);
    }
    return count;
}
static void prepare_profile(void)
{
    ULONG far_address = (ULONG)&headlight_far;
    ULONG kept = 0;
    for (ULONG i = 0; i < profile_count; i++) {
        ULONG a = profile_address[i];
        if (!a) {
            profile_address[kept] = 0, profile_pop[kept++] = 0;
            continue;
        }
        if (a == PROFILE_REACH) {  // needs a shorter reach, patched in, to compare with
            if (headlight_short < 100.0f && matches(G_HEADLIGHT_FAR_READ, &far_address, 4)) {
                profile_address[kept] = a, profile_pop[kept++] = 0;
                headlight_far = 100.0f;
            }
            continue;
        }
        if (a == G_MODEL_CHOICE) {
            if (far_size) profile_address[kept] = a, profile_pop[kept] = profile_pop[i], kept++;
            continue;
        }
        if (a == G_WORLD_PASS_CALL) {
            if (calls_match(&world_pass_call, 1, G_DRAW_QUEUE)) retarget_call(G_WORLD_PASS_CALL, G_DRAW_QUEUE, world_pass);
            if (!call_matches(G_WORLD_PASS_CALL, (ULONG)world_pass)) continue;
            profile_address[kept] = a, profile_pop[kept++] = 0;
            continue;
        }
        if (a == PROFILE_MASK || a == PROFILE_OVERLAP || a == G_LIGHT_PASS_CALL || a == G_HUD_LAYER_CALL) {
            if (a == PROFILE_MASK) {
                if (calls_match(&world_pass_call, 1, G_DRAW_QUEUE)) retarget_call(G_WORLD_PASS_CALL, G_DRAW_QUEUE, world_pass);
                if (!call_matches(G_WORLD_PASS_CALL, (ULONG)world_pass)) continue;
            } else if (a == PROFILE_OVERLAP ? !want_overlap : !lean_passes)
                continue;  // only measured with their option on
            profile_address[kept] = a, profile_pop[kept++] = 0;
            continue;
        }
        if (a == PROFILE_SMALL && profile_pop[i]) {  // the hook is in place already with NFSU2_MINSIZE
            if (min_pixels) profile_address[kept] = a, profile_pop[kept] = profile_pop[i], kept++;
            continue;
        }
        if (a == PROFILE_SMALL) {
            if (small_scale_set < DRAW_ALL) profile_address[kept] = a, profile_pop[kept++] = 0;
            continue;
        }
        if (a < 0x11000 || a >= 0x2E61E0 || !matches(a, (const void *)a, 3)) continue;
        const unsigned char *code = (const unsigned char *)a;
        bool site = profile_pop[i] & PROFILE_SITE;
        if (site ? code[0] != 0xE8 || !matches(a, code, 5) : code[0] != 0x53 && code[0] != 0x55) {
            note("NFSU2: profile %x: starts %x, left out", a, code[0]);
            continue;
        }
        profile_address[kept] = a, profile_pop[kept] = profile_pop[i];
        for (int k = 0; k < 5; k++) profile_original[kept][k] = code[k];
        kept++;
    }
    profile_count = kept;
    profile_ready = kept && want_timing;
    if (profile_ready) note("NFSU2: profiling %u functions, %u frames each per round", kept, PROFILE_HALF * 8);
}
static void apply_skip(void)
{
    for (ULONG i = 0; i < skip_count; i++) {
        ULONG a = skip_address[i];
        unsigned char now[3] = { 0 }, ret_n[3] = { 0xC2, (unsigned char)skip_pop[i], (unsigned char)(skip_pop[i] >> 8) };
        if (a < 0x11000 || a >= 0x2E61E0 || !matches(a, (const void *)a, 3)) continue;
        for (int k = 0; k < 3; k++) now[k] = ((const unsigned char *)a)[k];
        if (now[0] != 0x53 && now[0] != 0x55) {
            note("NFSU2: skip %x: starts %x, not changed", a, now[0]);
            continue;
        }
        static const unsigned char plain_ret = 0xC3;
        if (skip_pop[i] ? patch(a, now, ret_n, 3) : patch(a, now, &plain_ret, 1)) note("NFSU2: skip %x (ret %u)", a, skip_pop[i]);
    }
}
// Unless NFSU2_POSTFX=True, the two other full-screen effect groups are skipped (cdecl, "push ebp").
#define G_POSTFX_A 0x000A9760u
#define G_POSTFX_B 0x000A99F0u  // depth of field

// The depth of field pass is also the only code that turns on smoothing for
// texture stage 2, and leaves it on. The headlights' 128x64 light picture is
// drawn with that setting: without it each of its pixels is a hard-edged tile
// on the road. So the skipped pass still makes the setting, the game's way:
// D3D's value, the game's copy of it, and D3D's "stage 2 changed" bit.
#define G_STAGE2_MAG 0x002F740Cu
#define G_STAGE2_MIN 0x002F7410u
#define G_STAGE2_MAG_COPY 0x003EA3FCu
#define G_STAGE2_MIN_COPY 0x003EA400u
#define G_D3D_CHANGED 0x002F72F8u
#define FILTER_LINEAR 2
static const unsigned char postfx_b_prologue[6] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF0 };
static void smooth_stage2(void)
{
    volatile ULONG *mag = (volatile ULONG *)G_STAGE2_MAG, *min = (volatile ULONG *)G_STAGE2_MIN;
    if (*mag == FILTER_LINEAR && *min == FILTER_LINEAR) return;
    *mag = *min = FILTER_LINEAR;
    *(volatile ULONG *)G_STAGE2_MAG_COPY = *(volatile ULONG *)G_STAGE2_MIN_COPY = FILTER_LINEAR;
    *(volatile ULONG *)G_D3D_CHANGED |= 4;
}

// NFSU2_SPEEDBLUR=False skips the speed blur (a cdecl function that then returns at once).
// It is cheap: small pictures, and one full-screen mix at the end.
#define G_SPEED_BLUR 0x000A9180u   // speed zoom blur, starts "push ebx"
static const unsigned char push_ebx = 0x53, push_ebp = 0x55, ret = 0xC3;

// Tire smoke on the road (wheelspin, skid, drift) tanks drift races. The road
// surface types name their effects (XETT_ROAD_SP/_SK/_DR, with speed ranges)
// and the game finds them by name hash when a race loads; with the first letter
// changed none is found and no smoke is spawned (tried live in xemu). Unless
// NFSU2_TIRESMOKE=True. Dirt, grass and water sprays keep theirs.
static const ULONG tire_smoke_names[3] = { 0x0035CF88u, 0x0035CF98u, 0x0035CFA8u };
static const char effect_letter = 'X', no_effect_letter = 'Y';

// The car's headlights on the world: about 5 ms per frame. NFSU2_HEADLIGHTS=False
// switches them off: 0x1c7130 (stdcall, 2 arguments) returns at once.
#define G_HEADLIGHTS 0x001C7130u
static const unsigned char headlights_prologue[3] = { 0x55, 0x8B, 0xEC }, headlights_ret[3] = { 0xC2, 0x08, 0x00 };
static bool no_headlights;

// The function above only marks the world objects in the headlights' own view
// (view 9); each marked object is then drawn with the costlier HEADLIGHTS
// material. 0xa20f0 places that view every frame: near 1, about 143 degrees
// wide, far 100 m from a float. 0xa2cd0 hands 1 / that float to the vertex
// shader (the fade with distance, by the look of it), so both readers change
// together. A shorter reach marks fewer objects.
// NFSU2_HEADLIGHTRANGE = 10 to 100 (metres); works with the headlights on.
#define G_HEADLIGHT_FADE_READ 0x000A2DB8u  // operand of fdiv dword [0x3996b0]
static const ULONG stock_headlight_far = 0x003996B0u;

// NFSU2_FASTPAD=True: the game reads the pads at the end of every frame and keeps
// the last two readings. 0x1c2080 hands them out as "now" and "before", but it
// counts from the place the next reading will go to, so the two are swapped: every
// stick, trigger and button counts a frame late, 33 ms at 30 fps. Three bytes put
// them right. The car then also drives the same line at any frame rate (xemu, one
// scripted drive at 20, 30 and 60 fps: 0.1 degrees apart at most, 0.7 before).
#define G_PAD_ORDER 0x001C209Fu
static const unsigned char pad_stock[3] = { 0x8D, 0x50, 0xFF },  // lea edx, [eax-1]
                           pad_ours[3] = { 0x8B, 0xD0, 0x40 };   // mov edx, eax ; inc eax
static bool fast_pad;

// The defaults are what was tuned on .27 (128 MB, overclocked) until native 720p held 30 fps
// nearly everywhere: everything that saves time without a visible difference is on, and
// the effects that cost a lot are off.
static void read_options(void)
{
    char *text = ini_load();  // NULL without any file: every option then has its default
    ULONG w = 0, range = 100;
    ini_number(ini_value(text, "NFSU2_RENDERWIDTH"), &w);
    render_w = w >= 640 && w <= OUT_W && w % 64 == 0 ? w : OUT_W, render_h = render_w * 9 / 16;
    float pull = ini_bool(text, "NFSU2_OVERSCAN", false) ? OVERSCAN_PULL : 0.0f;
    hud_push_x = HUD_PUSH_X - pull, hud_push_down = HUD_PUSH_DOWN - pull, hud_push_up = HUD_PUSH_UP - pull;

    // The look.
    no_speed_blur = !ini_bool(text, "NFSU2_SPEEDBLUR", true);
    no_postfx = !ini_bool(text, "NFSU2_POSTFX", false);
    no_tire_smoke = !ini_bool(text, "NFSU2_TIRESMOKE", false);
    no_headlights = !ini_bool(text, "NFSU2_HEADLIGHTS", true);
    color_filter = ini_bool(text, "NFSU2_COLORFILTER", true);
    ini_number(ini_value(text, "NFSU2_HEADLIGHTRANGE"), &range);
    headlight_far = headlight_short = range >= 10 && range <= 100 ? (float)range : 100.0f;

    // Speed.
    want_60fps = ini_bool(text, "NFSU2_60FPS", false);
    third_buffer = ini_bool(text, "NFSU2_THIRDBUFFER", true);
    want_overlap = overlap = ini_bool(text, "NFSU2_OVERLAP", true);
    fast_pad = ini_bool(text, "NFSU2_FASTPAD", true);
    lean_passes = ini_bool(text, "NFSU2_LEANPASSES", true);
    fast_lights = ini_bool(text, "NFSU2_FASTLIGHTS", true);
    min_pixels = 30, far_size = 80;
    ini_number(ini_value(text, "NFSU2_MINSIZE"), &min_pixels);
    if (min_pixels > 100) min_pixels = 100;
    ini_number(ini_value(text, "NFSU2_FARLOD"), &far_size);

    // Tests.
    want_timing = hud_log = ini_bool(text, "NFSU2_TIMING", false);
    want_steps = want_timing && ini_bool(text, "NFSU2_STEPS", false);
    want_sampler = want_timing && ini_bool(text, "NFSU2_SAMPLER", false);
    race_interval = ini_bool(text, "NFSU2_NOVSYNC", false) ? INTERVAL_NOW : want_60fps ? 0 : INTERVAL_TWO;
    const char *skip = ini_value(text, "NFSU2_SKIP"), *profile = ini_value(text, "NFSU2_PROFILE");
    skip_count = skip ? parse_list(skip, skip_address, skip_pop, SKIP_MAX) : 0;
    profile_count = profile ? parse_list(profile, profile_address, profile_pop, PROFILE_MAX) : 0;
    ini_free(text);

    // How each of them starts.
    interval_ours = three = false, out_of_step = 0;
    tick = (ULONG)KeQueryPerformanceFrequency() / 1000;
    far_below = far_size, far_plants_only = 1;
    small_scale = small_scale_set = DRAW_ALL;
    tiny_paint = full_mask = false, kind_left_out = 0;
    last_fence = 0;
    color_sites = filter_seen = tint_seen = table_in_use = false;
    tint[0] = tint[1] = tint[2] = 1.0f;
    lean_lamps = lean_layers = lamps_on_frame = false;
    profile_ready = profile_off = profile_running = false, profile_index = profile_frame = profile_round = 0;
    for (int k = 0; k < PROFILE_MAX; k++) profile_sum[k][0] = profile_sum[k][1] = 0.0f, profile_n[k][0] = profile_n[k][1] = 0;
}

// --- switches in the overlay's MODS tab (overlay/api.h) -----------------------

#include "../overlay/api.h"

// A one-byte code switch: on = the original byte (the effect runs), off = ret.
typedef struct ByteSwitch { ULONG address; UCHAR original, replacement; } ByteSwitch;
static ByteSwitch speed_blur = { G_SPEED_BLUR, 0x53, 0xC3 };

static bool byte_on(void *context)
{
    ByteSwitch *s = context;
    return *(volatile UCHAR *)s->address == s->original;
}

static void byte_set(void *context, bool on)
{
    ByteSwitch *s = context;
    write_code((void *)s->address, on ? &s->original : &s->replacement, 1);
}

// Tire smoke: the road effects' names start with X (found) or Y (not found);
// the game looks them up when a race loads.
static bool smoke_on(void *context)
{
    (void)context;
    return *(volatile char *)tire_smoke_names[0] == effect_letter;
}

static void smoke_set(void *context, bool on)
{
    (void)context;
    for (int i = 0; i < 3; i++) write_code((void *)tire_smoke_names[i], on ? &effect_letter : &no_effect_letter, 1);
}

static bool filter_on(void *context)
{
    (void)context;
    return color_filter;
}

static void filter_set(void *context, bool on)
{
    (void)context;
    color_filter = on;
}

static bool pad_on(void *context)
{
    (void)context;
    return *(volatile UCHAR *)G_PAD_ORDER == pad_ours[0];
}

static void pad_set(void *context, bool on)
{
    (void)context;
    write_code((void *)G_PAD_ORDER, on ? pad_ours : pad_stock, 3);
}

// The bytes are the ones we know. matches() checks the page too: an XBE with
// the game's title id but not its code (or not mapped there) would fault.
static bool byte_known(const ByteSwitch *s)
{
    return matches(s->address, &s->original, 1) || matches(s->address, &s->replacement, 1);
}

static void add_switches(void)
{
    const OVERLAY *overlay = overlay_find();
    if (!overlay) return;
    // A patch skipped means another build: no switch either.
    if (byte_known(&speed_blur))
        overlay->add(&(OVERLAY_ITEM){ "Speed blur", OVERLAY_LIVE, byte_on, byte_set, &speed_blur });
    if (matches(tire_smoke_names[0], &effect_letter, 1) || matches(tire_smoke_names[0], &no_effect_letter, 1))
        overlay->add(&(OVERLAY_ITEM){ "Tire smoke", OVERLAY_NEXT_LOAD, smoke_on, smoke_set, NULL });
    if (color_sites) overlay->add(&(OVERLAY_ITEM){ "Color filter", OVERLAY_LIVE, filter_on, filter_set, NULL });
    if (matches(G_PAD_ORDER, pad_stock, 3) || matches(G_PAD_ORDER, pad_ours, 3))
        overlay->add(&(OVERLAY_ITEM){ "Fast pad", OVERLAY_LIVE, pad_on, pad_set, NULL });
}

static void title_loaded(void)
{
    // An image's mounter (xvbx -m, Repackinator) has the game's title id, not its code.
    if (CerbiosTitleId == TITLE_NFSU2 && MmIsAddressValid((PVOID)G_CLOCK_READ)) {
        read_options();  // per launch, so an ini edit needs no reboot
        apply_nfsu2();
        note(race_interval == INTERVAL_NOW ? "NFSU2: no vsync (test)" : race_interval ? "NFSU2: races at 30 fps" : "NFSU2: races at up to 60 fps");
        if (no_speed_blur && patch(G_SPEED_BLUR, &push_ebx, &ret, 1)) note("NFSU2: speed blur off");
        if (no_postfx && matches(G_POSTFX_B, postfx_b_prologue, sizeof postfx_b_prologue) &&
            patch(G_POSTFX_A, &push_ebp, &ret, 1)) {
            hook(G_POSTFX_B, postfx_b_prologue, smooth_stage2, JUMP);
            note("NFSU2: post effects off");
        }
        if (no_tire_smoke && patch(tire_smoke_names[0], &effect_letter, &no_effect_letter, 1) &&
            patch(tire_smoke_names[1], &effect_letter, &no_effect_letter, 1) &&
            patch(tire_smoke_names[2], &effect_letter, &no_effect_letter, 1))
            note("NFSU2: tire smoke off");
        if (no_headlights && patch(G_HEADLIGHTS, headlights_prologue, headlights_ret, 3)) note("NFSU2: headlights off");
        if (fast_pad && patch(G_PAD_ORDER, pad_stock, pad_ours, 3)) note("NFSU2: pad input a frame earlier");
        if (want_timing) note("NFSU2: clock reads the cycle counter with %x", *(const volatile USHORT *)G_CLOCK_READ);
        perf_plugin = want_timing ? perf_find() : NULL;
        ULONG far_ours = (ULONG)&headlight_far;
        if (!no_headlights && headlight_far < 100.0f && matches(G_HEADLIGHT_FAR_READ, &stock_headlight_far, 4) &&
            patch(G_HEADLIGHT_FADE_READ, &stock_headlight_far, &far_ours, 4) &&
            patch(G_HEADLIGHT_FAR_READ, &stock_headlight_far, &far_ours, 4))
            note("NFSU2: headlights reach %u m", (ULONG)headlight_far);
        if (fast_lights && !no_headlights) note(speed_up_lights() ? "NFSU2: headlights in 2 steps" : "NFSU2: headlights: other bytes than expected, left alone");
        if ((want_timing || want_overlap) && calls_match(fence_call, 1, G_BLOCK_ON_FENCE)) {
            retarget_call(G_FENCE_CALL, G_BLOCK_ON_FENCE, frame_fence);
            static const ULONG buffer_stock = 0xA0000, buffer_ours = COMMAND_BUFFER;
            if (want_overlap && patch(G_COMMAND_BUFFER, &buffer_stock, &buffer_ours, 4))
                note("NFSU2: game logic and GPU at the same time, command buffer %u KB", COMMAND_BUFFER >> 10);
        } else
            want_overlap = overlap = false;
        if (calls_match(&filter_call, 1, G_COLOR_FILTER) && calls_match(tint_calls, 2, G_LAYER) && calls_match(&swap_calls[0], 1, (ULONG)present_frame)) {
            retarget_call(G_FILTER_CALL, G_COLOR_FILTER, filter_pass);
            for (int i = 0; i < 2; i++) retarget_call(tint_calls[i], G_LAYER, tint_layer);
            color_sites = true;
            note(color_filter ? "NFSU2: color filter in the video output" : "NFSU2: no color filter");
        } else
            color_filter = false;
        // The post effects use the lamps' picture and may use the frame's alpha.
        if (lean_passes && !no_postfx) lean_passes = false, note("NFSU2: lean passes need the post effects off");
        if (lean_passes && calls_match(&light_pass_call, 1, G_LIGHT_PASS) && calls_match(&light_add_call, 1, G_COMPOSITE) &&
            calls_match(&hud_layer_call, 1, G_LAYER)) {
            retarget_call(G_LIGHT_PASS_CALL, G_LIGHT_PASS, light_pass);
            retarget_call(G_LIGHT_ADD_CALL, G_COMPOSITE, light_add);
            retarget_call(G_HUD_LAYER_CALL, G_LAYER, hud_layer);
            lean_lamps = lean_layers = true;
            note("NFSU2: lamps straight onto the frame, no alpha wipes");
        } else
            lean_passes = false;
        if (min_pixels && matches(G_WORLD_ENTRY, world_entry_stock, sizeof world_entry_stock)) {
            float scale = PIXELS_AT_1M / (float)min_pixels;
            small_scale = small_scale_set = scale * scale;
            hook(G_WORLD_ENTRY, world_entry_stock, world_entry, JUMP);  // 6 of the 9 bytes; the rest is never reached
            note("NFSU2: walls and plants under %u pixels left out", min_pixels);
        }
        if (far_size && matches(G_MODEL_CHOICE, model_choice_stock, sizeof model_choice_stock)) {
            hook(G_MODEL_CHOICE, model_choice_stock, model_choice, JUMP);  // 6 of the 7 bytes; the rest is never reached
            note("NFSU2: plants under size %u drawn as their simplest version", far_size);
        } else
            far_size = 0;
        apply_skip();
        prepare_profile();
        if (want_sampler) install_sampler();
        if (want_steps) install_steps();  // last: it keeps the targets the patches above have set
        add_switches();
    }
    else
        set_clamp(STOCK_CLAMP);
}

// Finds "mov ecx, 0x3fdf" in MmAllocateContiguousMemoryEx. 0x3fdf is 64 MB
// less 0x21 pages; with 128 MB the same margin below the top is used.
static bool find_kernel_sites(void)
{
    unsigned char *code = (unsigned char *)plugin->kexport(166);
    if (!code) return false;
    ULONG pages = total_pages();
    highest_page = pages - (0x4000 - STOCK_CLAMP);
    // A quick reboot (title -> dashboard) keeps the kernel in RAM, still raised by us.
    for (int i = 0; i < 0xC0 && !clamp_site; i++) {
        ULONG imm = *(ULONG *)(code + i + 1);
        if (code[i] == 0xB9 && (imm == STOCK_CLAMP || imm == highest_page)) clamp_site = code + i + 1;
    }
    if (!clamp_site || pages <= 0x4000) {
        note("MmAllocateContiguousMemoryEx at %x: clamp site %x, %u MB RAM", (ULONG)code, (ULONG)clamp_site, pages >> 8);
        return false;
    }
    return true;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION || !cerbios_supported()) {
        note("unsupported Cerbios build or loader ABI, not loading");
        return STATUS_UNSUCCESSFUL;
    }
    plugin = info;
    if (!find_kernel_sites()) {
        note("kernel clamp not found or 64 MB console, not loading");
        return STATUS_UNSUCCESSFUL;
    }
    if (!titlehook_install(info, title_loaded)) {
        note("title hook not installed, not loading");
        return STATUS_UNSUCCESSFUL;
    }
    note("loaded: clamp at %x, highest page %x", (ULONG)clamp_site, highest_page);
    return STATUS_SUCCESS;
}
