// capture.c: small pictures of the RUNNING title, made by the GPU.
//
// At a present of the title's, while one is wanted, a few words go into D3D's
// own push buffer, as perf's box does it (perf/osd.c, which explains the
// hook, CDevice and the 2D objects). The GPU copies the frame about to be
// shown into a picture in RAM, in order after the frame's drawing. Nothing
// waits for it: a last tiny copy writes the picture's number next to it, which
// the thread sees (capture_ready).
//
// Two ways:
//   - scaled: NV10_SCALED_IMAGE_FROM_MEMORY (class 0x89) shrinks the frame
//     to the picture's size, averaging, and to 16 bits: 150 KB for 320x240,
//     the CPU never reads the frame itself. D3D makes no such object, so it is
//     made here: 16 bytes of the GPU's instance memory (as nouveau does for
//     this chip: the class and zeros) and a handle in its table;
//   - whole: D3D's plain copy (0x5F), and the CPU shrinks. 1.2 MB for a 32-bit
//     480p frame, and the CPU reads all of its rows it uses. For when the first
//     does not work: with XDI_GPU = False, without the objects it needs, or when
//     the first scaled picture comes out untouched (xemu knows no class 0x89).
//
// The picture is cached memory (uncached reads would cost more than the
// compression) and the GPU writes past the caches, so they are flushed before
// it is read: 128 KB of cache, a fraction of a millisecond.
#include "xdi.h"
#include "../perf/api.h"

#define FRAME_COUNTER 0x80016828u    // Cerbios 3.1.0: called at each present (perf/osd.c)
#define D3D_DEVICE_AT 0x8004313Cu    // the address of the title's g_pDevice
#define D3D_PATCHED_AT 0x80043140u   // the title's present/swap function Cerbios patched
#define LONG_WAIT_MS 2000

CAPTURE capture;

// --- shared between the thread and present() ---------------------------------------

static volatile u32 wanted;    // the picture's number while one is asked for; present() sets it to 0
static volatile u32 number;    // the last one asked for
static volatile bool pushed;   // the GPU has its commands for it
static u32 asked_ms;

static u8 *picture;            // cached; NULL: none
static u32 picture_physical, picture_bytes;
static u32 picture_pitch, picture_bpp;
static bool whole;             // the picture is the frame as it is
static bool scaling_failed;    // not again for this title

// What present() saw of the frame, for the picture's size.
static volatile u32 frame_width, frame_height, frame_bpp;

// The number to copy, and where the GPU puts it. Uncached, a line each.
typedef struct { volatile u32 source, pad[15], done, pad2[15]; } Token;
static Token *token;
static u32 token_physical;

static u16 *shrunk;            // whole: four lines of the picture
#define SHRUNK_PIXELS 1024

// --- the GPU's objects ----------------------------------------------------------------

#define NV2A 0xFD000000u
#define PFIFO_RAMHT (*(volatile u32 *)(NV2A + 0x2210))
#define PGRAPH_CTX_TABLE (*(volatile u32 *)(NV2A + 0x400780))
#define RAMIN (NV2A + 0x700000)
#define INSTANCE_BYTES 0x5000u  // D3D's part of the instance memory, from the handle table on
#define CONTEXT_BYTES 0x37F0u   // PGRAPH's saved state
#define CLASS_KELVIN 0x97
#define CLASS_SCALED 0x89
#define CLASS_SURFACES 0x62
#define CLASS_NULL 0x30
#define CLASS_DMA 0x3D          // memory, both ways
// D3D binds an object here anew before each use (as perf does). Not 5, unused
// in the oldest D3D: later ones mark the GPU's progress through it, and wait
// for the mark forever once another object is bound (the dashboard, in xemu).
#define SUBCHANNEL 4

static u32 scaled_object, surfaces_object, null_object, memory_object;  // handles; 0: none

static volatile u32 *instance_word(u32 instance, u32 word) { return (volatile u32 *)(RAMIN + (instance << 4) + word * 4); }

// Finds D3D's handles by class, as perf does, and adds one for the scaled copy.
static void find_objects(void)
{
    u32 table = PFIFO_RAMHT, base = (table >> 4 & 0x1F) << 12, slots = (0x1000u << (table >> 16 & 3)) / 8;
    volatile u32 *entry = (volatile u32 *)(RAMIN + base);
    u32 used_end = base + 0x1000, free_handle = 0;
    scaled_object = surfaces_object = null_object = memory_object = 0;
    for (u32 i = 0; i < slots; i++) {
        u32 handle = entry[i * 2], context = entry[i * 2 + 1], instance = context & 0xFFFF;
        if (!(context & 0x80000000u) || !handle) {
            // A handle below 512 is its own place in a table of 4 KB.
            if (i > 32 && i < 512 && !handle && !context) free_handle = i;
            continue;
        }
        u32 class = *instance_word(instance, 0), end = (instance << 4) + ((class & 0xFF) == CLASS_KELVIN ? 0x330 : 16);
        if ((context >> 16 & 3) == 1) {  // the graphics engine's
            if ((class & 0xFF) == CLASS_SCALED) {  // made at an earlier frame
                scaled_object = handle;
                continue;
            }
            if ((class & 0xFF) == CLASS_SURFACES) surfaces_object = handle;
            if ((class & 0xFF) == CLASS_NULL) null_object = handle;
        }
        // All of memory, from 0, as video memory (target 0): what D3D's own copies use.
        if ((class & 0xFFF) == CLASS_DMA && !(class >> 16 & 3) && *instance_word(instance, 1) >= 0x03FFFFFF &&
            !(*instance_word(instance, 2) & 0xFFFFF000u))
            memory_object = handle;
        if (end > used_end) used_end = end;
    }
    u32 state = *(volatile u32 *)(RAMIN + ((PGRAPH_CTX_TABLE & 0xFFFF) << 4)) & 0xFFFF;  // where PGRAPH's state is saved
    if (state && (state << 4) + CONTEXT_BYTES > used_end) used_end = (state << 4) + CONTEXT_BYTES;

    bool room = false;
    u32 instance = (base + INSTANCE_BYTES - 16) >> 4;
    if (!scaled_object && surfaces_object && null_object && memory_object && free_handle && (table >> 16 & 3) == 0) {
        room = used_end <= instance << 4;
        for (u32 i = 0; i < 4; i++) room = room && !*instance_word(instance, i);
        if (room) {
            *instance_word(instance, 1) = 0;
            *instance_word(instance, 2) = 0;
            *instance_word(instance, 3) = 0;
            *instance_word(instance, 0) = CLASS_SCALED;
            entry[free_handle * 2] = free_handle;
            entry[free_handle * 2 + 1] = 0x80000000u | 1u << 16 | instance;
            (void)*instance_word(instance, 0);  // the writes are done
            scaled_object = free_handle;
        }
    }
    note("gpu: surfaces %x, null %x, memory %x; instance memory %x-%x, used to %x: scaled copy %x", surfaces_object, null_object,
         memory_object, base, base + INSTANCE_BYTES, used_end, scaled_object);
}

// --- D3D's device (perf/osd.c) ----------------------------------------------------------

static int frame_buffers = -1;  // word index of m_pFrameBuffer in CDevice; -1 not looked, -2 not found

static bool readable(u32 address) { return address >= 0x10000u && MmIsAddressValid((PVOID)address) && MmIsAddressValid((PVOID)(address + 20)); }

static void find_frame_buffers(const u32 *device)
{
    frame_buffers = -2;
    for (int i = 6; i < 8192; i++) {
        if (!MmIsAddressValid((PVOID)&device[i + 2])) break;
        u32 a = device[i], b = device[i + 1], count = 0;
        for (int k = 1; k <= 3; k++)
            if (device[i - k] == 2 || device[i - k] == 3) count = device[i - k];
        if (!count || !readable(a) || !readable(b)) continue;
        bool target = false;
        for (int k = 2; k <= 6 && k <= i; k++) target |= device[i - k] == a;
        if (!target) continue;
        u32 da = ((const u32 *)a)[1] & 0x0FFFFFFF, db = ((const u32 *)b)[1] & 0x0FFFFFFF;
        if (!da || !db || da == db) continue;
        frame_buffers = i;
        return;
    }
}

// --- the presents (the title's thread) ------------------------------------------------------

#define METHOD(count, subchannel, method) ((u32)(count) << 18 | (u32)(subchannel) << 13 | (method))
#define R5G6B5 4  // the 2D surfaces' formats (0x62)
#define A8R8G8B8 0xA

static u32 *push_surfaces(u32 *put, u32 format, u32 from_pitch, u32 to_pitch, u32 from, u32 to)
{
    *put++ = METHOD(4, 3, 0x300);
    *put++ = format;
    *put++ = from_pitch | to_pitch << 16;
    *put++ = from;
    *put++ = to;
    return put;
}

static u32 *push_copy(u32 *put, u32 width, u32 height)
{
    *put++ = METHOD(3, 2, 0x300);
    *put++ = 0;
    *put++ = 0;
    *put++ = width | height << 16;
    return put;
}

static void present(void)
{
    if (!wanted || pushed) return;
    u32 at = *(volatile u32 *)D3D_DEVICE_AT;
    if (!readable(at)) return;
    u32 *device = *(u32 **)at;
    if (!readable((u32)device)) return;
    if (frame_buffers == -1) find_frame_buffers(device), find_objects();
    if (frame_buffers < 0) {
        capture.state = XDI_NO_FRAMES;
        return;
    }
    const u32 *surface = (const u32 *)device[frame_buffers];  // the frame this present shows
    if (!readable((u32)surface) || !surface[4]) return;
    u32 size = surface[4], width = (size & 0xFFF) + 1, height = (size >> 12 & 0xFFF) + 1, pitch = ((size >> 24) + 1) * 64;
    u32 bpp = pitch >= width * 4 ? 32 : 16, frame = surface[1] & 0x0FFFFFFF;
    if (width != frame_width || height != frame_height || bpp != frame_bpp) {  // the thread makes a picture for it first
        frame_width = width, frame_height = height, frame_bpp = bpp;
        wanted = 0;
        return;
    }
    if (!picture) return;
    u32 *put = (u32 *)device[0], *threshold = (u32 *)device[1];
    if (!readable((u32)put) || put >= threshold) return;  // below it, D3D keeps 128 words free

    token->source = wanted;
    if (whole) {
        put = push_surfaces(put, bpp == 16 ? R5G6B5 : A8R8G8B8, pitch, picture_pitch, frame, picture_physical);
        put = push_copy(put, width, height);
    } else {
        u32 w = capture.width, h = capture.height, dx = (width << 20) / w, dy = (height << 20) / h;
        put = push_surfaces(put, R5G6B5, pitch, picture_pitch, frame, picture_physical);
        *put++ = METHOD(1, SUBCHANNEL, 0), *put++ = scaled_object;
        *put++ = METHOD(6, SUBCHANNEL, 0x184);
        *put++ = memory_object;                      // the frame's memory
        for (int i = 0; i < 4; i++) *put++ = null_object;  // pattern, rop, beta, beta4
        *put++ = surfaces_object;
        *put++ = METHOD(9, SUBCHANNEL, 0x2FC);
        *put++ = 1;                                  // colours cut to 16 bits, not dithered: flat stays flat
        *put++ = bpp == 16 ? 7 : 4;                  // R5G6B5 or X8R8G8B8
        *put++ = 3;                                  // SRCCOPY
        *put++ = 0, *put++ = w | h << 16;            // clip
        *put++ = 0, *put++ = w | h << 16;            // out
        *put++ = dx, *put++ = dy;                    // 12.20
        *put++ = METHOD(4, SUBCHANNEL, 0x400);
        *put++ = ((width + 1) & ~1u) | height << 16;
        *put++ = pitch | 1u << 16 | 1u << 24;        // from pixel centres, bilinear
        *put++ = frame;
        // Between the pixels one of the picture's covers: at half size the average of 2x2. 12.4
        *put++ = ((dx - (1u << 20)) >> 17) | ((dy - (1u << 20)) >> 17) << 16;
    }
    put = push_surfaces(put, R5G6B5, 64, 64, token_physical, token_physical + 64);
    put = push_copy(put, 2, 1);
    device[0] = (u32)put;
    pushed = true;
    wanted = 0;
    capture.state = XDI_STREAMING;
}

// --- the hook --------------------------------------------------------------------------------

// push ebp; mov ebp, esp; call 0x800167FD: the frame counter's first 8 bytes.
static const u8 frame_counter_start[8] = { 0x55, 0x8B, 0xEC, 0xE8, 0xCD, 0xFF, 0xFF, 0xFF };

static __attribute__((naked, used)) void counter_entry(void)  // the frame counter as it was
{
    __asm__ volatile("pushl %ebp\n"
                     "movl %esp, %ebp\n"
                     "pushl $0x80016830\n"  // where the moved call returns to
                     "pushl $0x800167FD\n"  // the moved call
                     "ret\n");
}

static u32 before = (u32)0;  // whoever had the presents before: the counter, or perf (whose box is then in the picture)

static __attribute__((naked, used)) void present_entry(void)  // stdcall, 1 argument
{
    __asm__ volatile("pushl 4(%%esp)\n"
                     "call *%0\n"
                     "pushal\n"
                     "call %P1\n"
                     "popal\n"
                     "ret $4\n" ::"m"(before), "i"(present));
}

static u32 write_on(void)  // kernel code can be written until write_off
{
    u32 flags;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(flags)::"memory");
    __asm__ volatile("movl %%cr0, %%eax\n"
                     "andl $0xFFFEFFFF, %%eax\n"
                     "movl %%eax, %%cr0\n" ::: "eax", "memory");
    return flags;
}

static void write_off(u32 flags)
{
    __asm__ volatile("movl %%cr0, %%eax\n"
                     "orl $0x10000, %%eax\n"
                     "movl %%eax, %%cr0\n" ::: "eax", "memory");
    __asm__ volatile("pushl %0; popfl" ::"r"(flags) : "cc", "memory");
}

static void patch_counter(const u8 bytes[8])
{
    u32 flags = write_on();
    for (int i = 0; i < 8; i++) ((volatile u8 *)FRAME_COUNTER)[i] = bytes[i];
    write_off(flags);
}

static HAL_SHUTDOWN_REGISTRATION shutdown;
static VOID NTAPI on_shutdown(PHAL_SHUTDOWN_REGISTRATION registration)
{
    (void)registration;
    patch_counter(frame_counter_start);  // a quick reboot keeps kernel code but not this plugin
}

static bool perf_there(void)
{
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, PERF_DEVICE);
    if (!NT_SUCCESS(ObReferenceObjectByName(&name, 0, IoDeviceObjectType, NULL, (PVOID *)&device))) return false;
    ObfDereferenceObject(device);
    return true;
}
static bool with_perf;

void capture_start(void)
{
    const u8 *site = (const u8 *)FRAME_COUNTER;
    bool jump = site[0] == 0xE9 && site[5] == 0x90 && site[6] == 0x90 && site[7] == 0x90, original = true;
    for (int i = 0; i < 8; i++) original = original && site[i] == frame_counter_start[i];
    if (!jump && !original) {
        note("Cerbios' frame counter is not as known (%x): no picture", *(const u32 *)site);
        capture.state = XDI_NO_HOOK;
        return;
    }
    // perf loads before this and hooks the same place (a jump without it is
    // an earlier title's, to memory that is gone).
    with_perf = perf_there();
    before = jump && with_perf ? FRAME_COUNTER + 5 + *(const u32 *)(site + 1) : (u32)counter_entry;
    u32 rel = (u32)present_entry - (FRAME_COUNTER + 5);
    shutdown.NotificationRoutine = on_shutdown;
    HalRegisterShutdownNotification(&shutdown, TRUE);
    patch_counter((const u8[8]){ 0xE9, (u8)rel, (u8)(rel >> 8), (u8)(rel >> 16), (u8)(rel >> 24), 0x90, 0x90, 0x90 });
}

// Halo 2's 720p XBE hooks its present over Cerbios' jump, and the frame
// counter is not called any more: perf/osd.c, chain_title_hook. perf does it
// for both when it is there.
static volatile u32 chain_target;
static const u32 frame_counter = FRAME_COUNTER;

static void __attribute__((naked)) chain_entry(void)
{
    __asm__ volatile("pushal\n"
                     "pushl $0\n"
                     "call *%0\n"
                     "popal\n"
                     "pushl %1\n"
                     "ret\n" ::"m"(frame_counter), "m"(chain_target));
}

void capture_chain(void)
{
    if (with_perf || capture.state == XDI_NO_HOOK) return;
    u8 *site = *(u8 *const volatile *)D3D_PATCHED_AT;
    if ((u32)site < 0x10000 || !MmIsAddressValid(site) || !MmIsAddressValid(site + 5)) return;
    if (site[0] != 0x68 || site[5] != 0xC3) return;  // Cerbios' own jump, or not a push/ret hook
    u32 target = *(u32 *)(site + 1);
    if (target == (u32)chain_entry) return;
    chain_target = target;
    u32 flags = write_on();
    *(u32 *)(site + 1) = (u32)chain_entry;
    write_off(flags);
    note("the title hooked its present at %x itself (to %x): chained", (u32)site, target);
}

// --- the thread ------------------------------------------------------------------------------

#define MARK 0xA5C35A3Cu  // in a scaled picture before its first copy: still there = no copy

static u32 *corner(int which) { return (u32 *)(picture + (which & 1) * (picture_pitch * (capture.height - 1)) + (which >> 1) * (capture.width * 2 - 4)); }

static bool make_picture(u32 lines, bool gpu_scale)
{
    static u32 for_width, for_height, for_bpp;
    u32 width = frame_width, height = frame_height, bpp = frame_bpp;
    bool copy_whole = !gpu_scale || !scaled_object || scaling_failed;
    if (picture && for_width == width && for_height == height && for_bpp == bpp && whole == copy_whole) return true;
    if (picture) MmFreeContiguousMemory(picture);  // no copy is on its way: capture_ask looked
    picture = NULL;

    if (!token) {
        token = MmAllocateContiguousMemoryEx(sizeof *token, 0, 0x3FFFFFF, 0, PAGE_READWRITE | PAGE_NOCACHE);
        if (!token) return false;
        token_physical = (u32)MmGetPhysicalAddress(token);
        token->source = token->done = 0;
    }
    if (lines > height) lines = height;
    lines &= ~3u;
    capture.height = lines;
    capture.width = (lines * width / height + 4) & ~7u;
    if (capture.width > width) capture.width = width & ~7u;
    if (capture.width > SHRUNK_PIXELS) capture.width = SHRUNK_PIXELS;
    capture.source_width = width, capture.source_height = height;
    capture.gpu_scaled = !copy_whole;
    whole = copy_whole;
    picture_bpp = whole ? bpp : 16;
    picture_pitch = ((whole ? width : capture.width) * (picture_bpp / 8) + 63) & ~63u;
    picture_bytes = picture_pitch * (whole ? height : capture.height);
    if (whole && !shrunk && !(shrunk = ExAllocatePool(SHRUNK_PIXELS * 4 * sizeof(u16)))) return false;
    picture = MmAllocateContiguousMemoryEx(picture_bytes, 0x400000, 0x3FFFFFF, 0, PAGE_READWRITE);
    if (!picture) {
        static u32 told;  // tried again and again, told once
        if (told != picture_bytes) note("no memory for the picture (%u bytes)", picture_bytes);
        told = picture_bytes;
        return false;
    }
    picture_physical = (u32)MmGetPhysicalAddress(picture);
    for (int i = 0; !whole && i < 4; i++) *corner(i) = MARK;
    __asm__ volatile("wbinvd");  // nothing of ours may be written over the GPU's later
    for_width = width, for_height = height, for_bpp = bpp;
    note("picture: %ux%u of %ux%u, %u bits, %s, %u bytes at %x", capture.width, capture.height, width, height, bpp,
         whole ? "copied whole" : "shrunk by the GPU", picture_bytes, picture_physical);
    return true;
}

bool capture_ask(u32 lines, bool gpu_scale)
{
    if (wanted || pushed || capture.state == XDI_NO_HOOK) return false;
    if (frame_width && !make_picture(lines, gpu_scale)) {
        capture.state = XDI_NO_MEMORY;
        return false;
    }
    asked_ms = now_ms();
    if (!++number) number = 1;
    __asm__ volatile("" ::: "memory");
    wanted = number;
    return true;
}

bool capture_ready(void)
{
    if (!pushed || token->done != number) return false;
    __asm__ volatile("wbinvd");  // what the caches still have of the last picture
    if (whole || scaling_failed) return true;
    static bool checked;
    if (checked) return true;
    checked = true;
    int untouched = 0;
    for (int i = 0; i < 4; i++) untouched += *corner(i) == MARK;
    if (untouched < 4) return true;
    note("gpu: the scaled copy did nothing: frames are copied whole");
    scaling_failed = true;
    pushed = false;
    return false;
}

bool capture_failed(void)
{
    static u32 told;
    if (!pushed || now_ms() - asked_ms < LONG_WAIT_MS) return false;
    if (told != number) note("gpu: picture %u is not there after %u ms (last done: %u)", number, LONG_WAIT_MS, token->done);
    told = number;
    return true;
}

const u16 *capture_lines(u32 row, u32 *pitch)
{
    if (!whole) {
        *pitch = picture_pitch;
        return (const u16 *)(picture + row * 4 * picture_pitch);
    }
    // Two of the frame's pixels for each of the picture's, half a step apart both ways.
    u32 step_x = (capture.source_width << 16) / capture.width, step_y = (capture.source_height << 16) / capture.height;
    u16 *out = shrunk;
    *pitch = capture.width * 2;
    for (u32 y = row * 4; y < row * 4 + 4; y++) {
        const u8 *a = picture + (y * step_y >> 16) * picture_pitch, *b = picture + ((y * step_y + step_y / 2) >> 16) * picture_pitch;
        u32 at = 0;
        for (u32 x = 0; x < capture.width; x++, at += step_x) {
            u32 p, q, xa = at >> 16, xb = (at + step_x / 2) >> 16;
            if (picture_bpp == 16) {
                p = ((const u16 *)a)[xa], q = ((const u16 *)b)[xb];
            } else {
                p = ((const u32 *)a)[xa], q = ((const u32 *)b)[xb];
                p = (p >> 8 & 0xF800) | (p >> 5 & 0x7E0) | (p >> 3 & 0x1F);
                q = (q >> 8 & 0xF800) | (q >> 5 & 0x7E0) | (q >> 3 & 0x1F);
            }
            *out++ = (u16)((p & q) + (((p ^ q) & 0xF7DE) >> 1));
        }
    }
    return shrunk;
}

void capture_done(void) { pushed = false; }

bool capture_free(void)
{
    wanted = 0;
    if (pushed && token->done != number) return false;
    // present() may be between its look at wanted and pushed: it is on the
    // title's thread, below this one, so only for as long as it was interrupted.
    sleep_ms(20);
    if (pushed && token->done != number) return false;
    pushed = false;
    if (picture) MmFreeContiguousMemory(picture);
    if (shrunk) ExFreePool(shrunk);
    picture = NULL, shrunk = NULL;
    frame_width = 0;  // asked again before the next picture is made
    return true;
}
