// osd.c: the figures in a small box in a corner of the RUNNING title (MangoHud
// style), switched and placed on the overlay's PERF tab (PERF_OSD, PERF_CORNER
// in plugins.ini). It measures, so it must cost next to nothing:
//
//   - twice a second a thread (normal priority, asleep in between) draws the
//     box with the CPU (the dash's font, overlay/font.c) straight into one of two
//     small write-combined pictures the GPU reads. They are allocated only
//     once the box is drawn, as big as it is: 720p Halo 2 leaves ~1.1 MB free
//     even on 128 MB;
//   - at each of the title's presents, 36 words go into D3D's own push buffer:
//     D3D's 2D objects copy that picture onto the back buffer about to be
//     shown. The GPU does it after the frame's drawing, in order; nothing
//     waits, no state of the title's is touched but what D3D sends again
//     before each copy of its own (below).
//
// The presents: Cerbios 3.1.0 patches the title's D3D present/swap functions
// (at title start, with ENABLESCREENSHOTS or INAPPLCDENABLE) to kernel stubs
// that call its frame counter, kernel 0x80016828 (stdcall, one argument),
// before the original goes on (docs/cerbios-sdk.md). Its first 8 bytes become
// a jump to here. The stub also keeps where the title's D3D has g_pDevice:
// [[0x8004313C]] is D3D's CDevice (private/windows/directx/dxg/d3d8/se).
// A title that hooks that function itself afterwards (Halo 2's 720p XBE) is
// chained: chain_title_hook.
//
// D3D (device.hpp, dxgcreate.cpp, d3dbase.cpp):
//   - CDevice starts with its push buffer, XMETAL_PushBuffer { m_pPut,
//     m_pThreshold } (public xmetal.h: the same in every XDK): words are
//     written at m_pPut, which then moves on; D3D kicks the GPU itself;
//   - subchannel 2 holds D3D_RECTANGLE_COPY (class 0x5F), 3
//     D3D_RECTANGLE_COPY_SURFACES (0x62), with image contexts over all of
//     memory. CopyRects sends 0x62's format, pitch and offsets before every
//     copy, so ours leaves nothing stale; the copy's operation is set
//     to blend and back to SRCCOPY, D3D's default (find_blend);
//   - m_pFrameBuffer[3]: [0] the frame being drawn, which this present shows,
//     [1] the one shown now. Its place in CDevice differs between XDKs: found
//     by its neighbours (find_frame_buffers).
//     D3DSurface: Common, Data (GPU address), Lock, Format, Size (width-1,
//     height-1 and pitch/64-1, when not 0).
#include "../overlay/overlay.h"
#include "api.h"
#include "perf.h"

#define FRAME_COUNTER 0x80016828u
#define D3D_DEVICE_AT 0x8004313Cu  // the address of the title's g_pDevice
#define D3D_PATCHED_AT 0x80043140u  // the title's present/swap function Cerbios patched
#define LABEL 0xFFBEFA5E  // the dash's NavType lime
#define VALUE 0xFFFFFFFF
#define BACKGROUND 0xFF101810  // see-through where the copy can blend (find_blend); also the colour key
#define BACKGROUND_565 0x10C2
#define OPACITY 0x48000000  // of the background, 1.31 (10 bits count): 56 %
#define LINES 5  // the last only with a network
#define PICTURES 2  // one shown while the other is drawn

int _fltused;  // the compiler's marker for x87 use (no C runtime here)

// --- the picture (the thread) ----------------------------------------------------

// Write-combined, drawn in place, the GPU copies from them. Allocated only
// once the box is first drawn, as big as it is (~64 KB each at 720p): 720p
// Halo 2 leaves ~1.1 MB free even on 128 MB.
static u8 *pictures[PICTURES];
static u32 picture_physical[PICTURES], picture_bytes;
// What present() copies, set by the thread (one word: a torn read is not possible).
static volatile u32 shown;  // picture index | 1 << 8 when valid
static volatile u32 picture_w, picture_h, picture_pitch, picture_bpp;
// What present() saw of the back buffer, for the thread's next picture.
static volatile u32 target_height = 480, target_bpp = 32;

static void sleep_ms(u32 ms);

static void free_pictures(void)
{
    for (int i = 0; i < PICTURES; i++) {
        if (pictures[i]) MmFreeContiguousMemory(pictures[i]);
        pictures[i] = NULL;
    }
    picture_bytes = 0;
}

// Makes room for pictures of bytes each; false when there is no memory.
static bool make_pictures(u32 bytes)
{
    if (bytes <= picture_bytes) return true;
    shown = 0;
    if (picture_bytes) sleep_ms(100);  // copies already pushed are done with the old ones
    free_pictures();
    bytes = (bytes + 4095) & ~4095u;
    for (int i = 0; i < PICTURES; i++) {
        pictures[i] = MmAllocateContiguousMemoryEx(bytes, 0x400000, 0x3FFFFFF, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!pictures[i]) {
            static u32 told;  // tried again at every drawing, told once
            if (told != bytes) note("osd: no memory for the box (%u bytes)", bytes);
            told = bytes;
            free_pictures();
            return false;
        }
        picture_physical[i] = (u32)MmGetPhysicalAddress(pictures[i]);
    }
    picture_bytes = bytes;
    return true;
}

static void draw_picture(Font *font, const PERF_WINDOW *w, u32 index)
{
    u32 height = target_height, bpp = target_bpp == 16 ? 16 : 32;
    float size = height * 0.021f, line = size * 1.6f;
    if (size < 15) size = 15, line = size * 1.6f;  // the dash font turns to mush below ~15 px (480p)
    char text[LINES][32];
    put(put_number(text[0], (w->cpu + 5) / 10), " %");
    put(put_number(text[1], (w->gpu + 5) / 10), " %");
    put(put_tenths(text[2], w->fps_x10), " fps");
    put(put_tenths(put(put_tenths(text[3], w->frame_avg_x10), " ms, worst "), w->frame_max_x10), " ms");
    put_rate(put(put_rate(text[4], w->net_down), ", up "), w->net_up);
    static const char *const labels[LINES] = { "CPU", "GPU", "FPS", "Frame", "Net" };
    int lines = w->network ? LINES : LINES - 1;
    float pad = size * 0.5f, column = pad + size * 3.6f;
    // A fixed width, from the widest line there normally is: a steady box, one allocation.
    u32 pw = (u32)(column + text_width(font, "00.0 ms, worst 000.0 ms", size) + pad) + 1;
    u32 ph = (u32)(lines * line + pad) + 1;
    u32 pitch = (pw * (bpp / 8) + 63) & ~63u;  // the 2D engine wants 64-byte pitches
    if (!make_pictures(pitch * ph)) return;
    u8 *out = pictures[index];
    Screen s = { out, pitch, pw, ph, bpp };
    for (u32 y = 0; y < ph; y++) {
        if (bpp == 32)
            for (u32 x = 0; x < pw; x++) ((u32 *)(out + y * pitch))[x] = BACKGROUND;
        else
            for (u32 x = 0; x < pw; x++) ((u16 *)(out + y * pitch))[x] = BACKGROUND_565;
    }
    for (int i = 0; i < lines; i++) {
        float y = pad * 0.6f + (i + 0.8f) * line;  // baseline
        text_draw(font, &s, labels[i], pad, y, size, LABEL);
        text_draw(font, &s, text[i], column, y, size, VALUE);
    }
    __asm__ volatile("sfence" ::: "memory");
    picture_w = pw, picture_h = ph, picture_pitch = pitch, picture_bpp = bpp;
    shown = index | 1u << 8;
}

static void sleep_ms(u32 ms)
{
    LARGE_INTEGER interval = { .QuadPart = -(LONGLONG)ms * 10000 };
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

// --- titles that hook their present themselves ----------------------------------
// Halo 2's 720p XBE (grimdoomer's .hacks) writes "push handler; ret" over the
// start of D3D's Swap while it starts, on top of Cerbios' jump: Cerbios then
// counts no frame and the box gets no present. Pointed at chain_entry instead,
// the frame is counted (Cerbios' counter, and so present()) and the title's
// handler runs as before.

static volatile u32 chain_target;
static const u32 frame_counter = FRAME_COUNTER;  // called through memory: no register is touched before pushal

static void __attribute__((naked)) chain_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushl $0\n"
                     "call *%0\n"  // stdcall, 1 argument: Cerbios' frame counter (and our present)
                     "popal\n"
                     "pushl %1\n"
                     "ret\n" ::"m"(frame_counter), "m"(chain_target));
}

static void chain_title_hook(void)
{
    u8 *site = *(u8 *const volatile *)D3D_PATCHED_AT;
    if ((u32)site < 0x10000 || !MmIsAddressValid(site) || !MmIsAddressValid(site + 5)) return;
    if (site[0] != 0x68 || site[5] != 0xC3) return;  // Cerbios' own jump, or not a push/ret hook
    u32 target = *(u32 *)(site + 1);
    if (target == (u32)chain_entry) return;
    chain_target = target;
    __asm__ volatile("pushfl\n"
                     "cli\n"
                     "movl %%cr0, %%eax\n"
                     "andl $0xFFFEFFFF, %%eax\n"
                     "movl %%eax, %%cr0\n" ::: "eax", "memory");
    *(u32 *)(site + 1) = (u32)chain_entry;
    __asm__ volatile("movl %%cr0, %%eax\n"
                     "orl $0x10000, %%eax\n"
                     "movl %%eax, %%cr0\n"
                     "popfl\n" ::: "eax", "memory");
    note("osd: the title hooked its present at %x itself (to %x): chained", (u32)site, target);
}

static VOID NTAPI osd_thread(PVOID context)
{
    (void)context;
    // Normal priority: it sleeps 500 ms between pictures (at 1 the dash, always busy, starved it).
    static Font font;
    bool font_ok = false;
    u32 next = 0;
    for (;;) {
        sleep_ms(500);
        settings_save();
        chain_title_hook();
        if (!osd_on || menu_open()) {
            shown = 0;
            continue;
        }
        if (!font_ok) {
            if (!(font_ok = font_open(&font, FONT_BODY))) continue;
            font_cache(&font);  // glyphs kept in memory: no file reads twice a second
        }
        PERF_WINDOW w;
        if (!perf_window(0, &w)) continue;
        draw_picture(&font, &w, next);
        next = (next + 1) % PICTURES;
    }
}

// --- the presents (the title's thread, any IRQL) -----------------------------------

static int frame_buffers = -1;  // word index of m_pFrameBuffer in CDevice; -1 not looked, -2 not found

/* The see-through box, as the XDK's SetCopyRectsState does it, in two copies:
 * the whole picture blended with one opacity (BLEND_AND, a beta object's
 * factor), then again with the background as colour key (SRCCOPY_AND), which
 * leaves only the text, solid. The GPU blends no format with alpha: with
 * A8R8G8B8 it raises an error, which D3D takes as fatal (the console hangs).
 * D3D makes the beta, colour key and null objects at device creation; their
 * handles are looked up in the GPU's object table (RAMHT: handle, then
 * instance / 16 | valid), by class, so none is assumed. Without them the box is
 * copied solid. Afterwards the copy is D3D's default again (SRCCOPY, neither
 * object); a title that set another state for its own copies would lose it. */
#define NV2A 0xFD000000u
#define PFIFO_RAMHT (*(volatile u32 *)(NV2A + 0x2210))
#define RAMIN (NV2A + 0x700000)
#define OPTIONS 4  // the subchannel D3D binds these on, anew before each use
#define CLASS_BETA 0x12
#define CLASS_NULL 0x30
#define CLASS_KEY 0x57
static u32 beta_object, key_object, null_object;  // handles; 0: not found

static void find_blend(void)
{
    u32 table = PFIFO_RAMHT, bytes = 0x1000u << (table >> 16 & 3);
    volatile u32 *entry = (volatile u32 *)(RAMIN + ((table >> 4 & 0x1F) << 12));
    beta_object = key_object = null_object = 0;
    for (u32 i = 0; i < bytes / 8; i++) {
        u32 handle = entry[i * 2], context = entry[i * 2 + 1];
        if (!(context & 0x80000000u) || !handle) continue;
        u32 class = *(volatile u32 *)(RAMIN + ((context & 0xFFFF) << 4)) & 0xFF;
        if ((context >> 16 & 3) != 1) continue;  // the graphics engine's
        if (class == CLASS_BETA) beta_object = handle;
        if (class == CLASS_KEY) key_object = handle;
        if (class == CLASS_NULL) null_object = handle;
    }
    if (!beta_object || !key_object) null_object = 0;
    note("osd: beta object %x, colour key %x, null %x: the box is %s", beta_object, key_object, null_object, null_object ? "see-through" : "solid");
}

static bool readable(u32 address) { return address >= 0x10000u && MmIsAddressValid((PVOID)address) && MmIsAddressValid((PVOID)(address + 20)); }

// D3D's device.hpp: m_pRenderTarget, m_pZBuffer, m_FrameBufferCount (2 or
// 3), m_pFrameBuffer[3], where [0] is the buffer being drawn (the render
// target until the title sets another) and [1] the one shown. Found as that
// pattern: a count of 2 or 3 just before, the render target 2-6 words before
// equal to [0] (XDKs differ in what lies between), and [0] and [1] surfaces at
// different addresses.
static void find_frame_buffers(const u32 *device)
{
    frame_buffers = -2;
    for (int i = 6; i < 8192; i++) {  // CDevice is large: its render state comes first
        if (!MmIsAddressValid((PVOID)&device[i + 2])) break;
        u32 a = device[i], b = device[i + 1], count = 0;
        for (int k = 1; k <= 3; k++)  // m_FrameBufferCount: just before, or a word or two earlier
            if (device[i - k] == 2 || device[i - k] == 3) count = device[i - k];
        if (!count || !readable(a) || !readable(b)) continue;
        bool target = false;  // m_pRenderTarget a few words before (4 in .27's dash: one field more than the source)
        for (int k = 2; k <= 6 && k <= i; k++) target |= device[i - k] == a;
        if (!target) continue;
        u32 da = ((const u32 *)a)[1] & 0x0FFFFFFF, db = ((const u32 *)b)[1] & 0x0FFFFFFF;
        if (!da || !db || da == db) continue;
        frame_buffers = i;
        note("osd: D3D's frame buffers at device + %x: %u of them, drawn %x, shown %x", i * 4, count, da, db);
        return;
    }
    note("osd: D3D's frame buffers not found (device %x): no box", (u32)device);
}

static void present(void)
{
    u32 now = shown;
    if (!(now & 0x100) || menu_open()) return;
    u32 at = *(volatile u32 *)D3D_DEVICE_AT;
    if (!readable(at)) return;
    u32 *device = *(u32 **)at;
    if (!readable((u32)device)) return;
    if (frame_buffers == -1) find_frame_buffers(device), find_blend();
    if (frame_buffers < 0) return;
    u32 next = device[frame_buffers];  // [0]: the frame this present shows
    if (!readable(next)) return;
    const u32 *surface = (const u32 *)next;
    u32 size = surface[4], width, height, pitch;
    if (size) {
        width = (size & 0xFFF) + 1, height = (size >> 12 & 0xFFF) + 1, pitch = ((size >> 24) + 1) * 64;
    } else {  // a power-of-two surface: not a frame buffer as D3D makes them
        return;
    }
    u32 bpp = pitch >= width * 4 ? 32 : 16;
    target_height = height, target_bpp = bpp;
    u32 pw = picture_w, ph = picture_h;
    if (picture_bpp != bpp || pw > width || ph > height) return;
    u32 corner = osd_corner;
    u32 x = corner & CORNER_RIGHT ? width - pw : 0, y = corner & CORNER_BOTTOM ? height - ph : 0;

    u32 *put = (u32 *)device[0], *threshold = (u32 *)device[1];
    if (!readable((u32)put) || put >= threshold) return;  // below it, D3D keeps 128 words free
    bool blend = null_object != 0;
    // NV062_SET_COLOR_FORMAT_LE_R5G6B5, _X8R8G8B8_O8R8G8B8 (blends) or _A8R8G8B8
    u32 format = bpp == 16 ? 0x4 : blend ? 0x7 : 0xA;
#define METHOD(count, subchannel, method) ((u32)(count) << 18 | (u32)(subchannel) << 13 | (method))
    *put++ = METHOD(4, 3, 0x300);  // subchannel 3 (0x62): format, pitch, source, destination
    *put++ = format;
    *put++ = picture_pitch | pitch << 16;
    *put++ = picture_physical[now & 0xFF];
    *put++ = surface[1] & 0x0FFFFFFF;
    if (blend) {
        *put++ = METHOD(1, OPTIONS, 0), *put++ = beta_object;
        *put++ = METHOD(1, OPTIONS, 0x300), *put++ = OPACITY;
        *put++ = METHOD(1, 2, 0x194), *put++ = beta_object;
        *put++ = METHOD(1, 2, 0x2FC), *put++ = 2;  // BLEND_AND
        *put++ = METHOD(3, 2, 0x300), *put++ = 0, *put++ = x | y << 16, *put++ = pw | ph << 16;
        *put++ = METHOD(1, OPTIONS, 0), *put++ = key_object;
        *put++ = METHOD(2, OPTIONS, 0x300);  // format (A16R5G6B5 or A8R8G8B8), colour
        *put++ = bpp == 16 ? 1 : 3, *put++ = bpp == 16 ? 0xFFFF0000u | BACKGROUND_565 : BACKGROUND;
        *put++ = METHOD(1, 2, 0x184), *put++ = key_object;
        *put++ = METHOD(1, 2, 0x2FC), *put++ = 0;  // SRCCOPY_AND: minds the key
    }
    *put++ = METHOD(3, 2, 0x300);  // subchannel 2 (0x5F): point in, point out, size
    *put++ = 0;
    *put++ = x | y << 16;
    *put++ = pw | ph << 16;
    if (blend) {
        *put++ = METHOD(1, 2, 0x2FC), *put++ = 3;  // SRCCOPY
        *put++ = METHOD(1, 2, 0x184), *put++ = null_object;
        *put++ = METHOD(1, 2, 0x194), *put++ = null_object;
    }
    device[0] = (u32)put;
}

// push ebp; mov ebp, esp; call 0x800167FD: the frame counter's first 8 bytes.
static const u8 frame_counter_start[8] = { 0x55, 0x8B, 0xEC, 0xE8, 0xCD, 0xFF, 0xFF, 0xFF };

static __attribute__((naked, used)) void present_entry(void)
{
    __asm__ volatile("pushal\n"
                     "call %P0\n"
                     "popal\n"
                     "pushl %%ebp\n"
                     "movl %%esp, %%ebp\n"
                     "pushl $0x80016830\n"  // where the moved call returns to
                     "pushl $0x800167FD\n"  // the moved call
                     "ret\n" ::"i"(present));
}

static void patch_site(const u8 bytes[8])
{
    u32 flags;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
    __asm__ volatile("movl %%cr0, %%eax\n"
                     "andl $0xFFFEFFFF, %%eax\n"
                     "movl %%eax, %%cr0\n" ::: "eax", "memory");
    for (int i = 0; i < 8; i++) ((volatile u8 *)FRAME_COUNTER)[i] = bytes[i];
    __asm__ volatile("movl %%cr0, %%eax\n"
                     "orl $0x10000, %%eax\n"
                     "movl %%eax, %%cr0\n" ::: "eax", "memory");
    __asm__ volatile("pushl %0; popfl" ::"r"(flags) : "cc", "memory");
}

// A quick reboot keeps kernel code but not plugin memory: without this, a next
// start without perf.dll (plugins skipped, or it was deleted) would jump into
// whatever is there now at its first frame.
static HAL_SHUTDOWN_REGISTRATION shutdown;
static VOID NTAPI on_shutdown(PHAL_SHUTDOWN_REGISTRATION registration)
{
    (void)registration;
    patch_site(frame_counter_start);
}

void osd_start(void)
{
    const u8 *site = (const u8 *)FRAME_COUNTER;
    // Plugins load again at every title start, elsewhere: an earlier load's
    // jump is pointed here again.
    bool ours = site[0] == 0xE9 && site[5] == 0x90 && site[6] == 0x90 && site[7] == 0x90;
    for (int i = 0; i < 8 && !ours; i++)
        if (site[i] != frame_counter_start[i]) {
            note("osd: Cerbios' frame counter is not as known (%x): no on-screen box", *(u32 *)site);
            return;
        }
    u32 rel = (u32)present_entry - (FRAME_COUNTER + 5);
    shutdown.NotificationRoutine = on_shutdown;
    HalRegisterShutdownNotification(&shutdown, TRUE);
    patch_site((const u8[8]){ 0xE9, (u8)rel, (u8)(rel >> 8), (u8)(rel >> 16), (u8)(rel >> 24), 0x90, 0x90, 0x90 });
    HANDLE thread;
    if (NT_SUCCESS(PsCreateSystemThread(&thread, NULL, osd_thread, NULL, FALSE))) NtClose(thread);
    note("osd: hooked Cerbios' frame counter (present)");
}
