// perf.dll: CPU, GPU and frame-time figures (api.h says how they are
// measured), served as \Device\Perf and shown on the overlay's PERF tab and
// in a box over the running title (osd.c).
//
// One periodic 1 ms kernel timer does all the sampling, at DISPATCH_LEVEL:
// PGRAPH's status, PCRTC_START (a flip), and once every 1000 ms the
// window's CPU figures from the PRCB. Readers copy under the same IRQL.
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#include "../titlehook.h"
#include "../overlay/api.h"
#include "../ini.h"
#include "../netcore/netcore.h"
#include "api.h"
#include "perf.h"

#define NV2A 0xFD000000u
#define PGRAPH_STATUS (*(volatile u32 *)(NV2A + 0x400700))
#define PCRTC_START (*(volatile u32 *)(NV2A + 0x600800))
// D3D's present counters (FLIP_INCREMENT_WRITE / the vblank's read side): they
// move on every present even when the picture shown stays at one address
// (the dash draws into its one front buffer).
#define PGRAPH_SURFACE (*(volatile u32 *)(NV2A + 0x400710))
#define SURFACE_WRITE_3D 0x00700000u  // FLIP_INCREMENT_WRITE: one step per present (READ_3D steps at the flip)
#define GPU_ANY (1u << 0)     // xbdm: "% GPU" (STATE)
#define GPU_FRONT (1u << 3)   // xbdm: "% GPU Frontend" (FE_3D)
#define GPU_BACK (1u << 27)   // xbdm: "% GPU Backend" (COMBINER)
#define WINDOW_MS 1000

// KPRCB (Xbox ntos/inc/i386.h), found through KPCR.Prcb at fs:[0x20]; the
// retail clock interrupt counts these at the same offsets (0x800424E4 in
// Cerbios 3.1.0: InterruptCount +0x10, DpcTime +0x14, InterruptTime +0x18,
// and the interrupted thread's KTHREAD.KernelTime +0x18). InterruptCount is no
// clock: every interrupt adds to it, the NIC's too (thousands a second).
typedef struct {
    void *current_thread, *next_thread, *idle_thread, *npx_thread;
    u32 interrupt_count, dpc_time, interrupt_time;
} PRCB;
#define THREAD_KERNEL_TIME(thread) (*(volatile u32 *)((u8 *)(thread) + 0x18))

static volatile PRCB *prcb;
static u32 counter_per_100us;  // performance counter ticks in 0.1 ms

static u32 div64(unsigned long long n, u32 d)  // the quotient must fit (no 64-bit helper here)
{
    u32 q, r;
    __asm__("divl %4" : "=a"(q), "=d"(r) : "a"((u32)n), "d"((u32)(n >> 32)), "rm"(d));
    (void)r;
    return q;
}

static u32 now_ms(void) { return div64(KeQueryInterruptTime(), 10000); }  // not KeTickCount: the overlay sets it back

static u32 counter(void) { return (u32)KeQueryPerformanceCounter(); }  // low half: wraps in ~5.8 s, deltas only

// --- sampling (DISPATCH_LEVEL) ---------------------------------------------------------

static PERF_WINDOW windows[PERF_WINDOWS];
static u32 window_next;  // into windows: the oldest
static struct { u32 end_ms; unsigned short ms_x10; } frames[PERF_FRAMES];
static u32 frame_next;

static struct {
    u32 start_ms;
    u32 idle, dpc, isr;  // PRCB at the window's start (1 ms ticks)
    u32 samples, any, front, back;
    u32 flips, frame_sum, frame_max;  // frame_*: ms x 10
    u32 net[4];  // net_now() at the window's start
} acc;
static u32 last_start, last_write, write_quiet, last_flip;
static bool flip_seen;

static KTIMER timer;
static KDPC timer_dpc;

static unsigned short percent_x10(u32 part, u32 whole) { return whole ? (unsigned short)(part * 1000u / whole) : 0; }

static const NETCORE *netcore;  // NULL: not loaded, no network figures

// The byte counters' low halves: only differences over a second are used.
static void net_now(u32 now[4])
{
    now[0] = (u32)netcore->nic->rx_bytes, now[1] = (u32)netcore->nic->tx_bytes;
    now[2] = (u32)netcore->vnic->rx_bytes, now[3] = (u32)netcore->vnic->tx_bytes;
}

static void close_window(u32 now, u32 idle, u32 dpc, u32 isr)
{
    u32 elapsed = now - acc.start_ms, busy = elapsed - (idle - acc.idle);
    if ((int)busy < 0) busy = 0;
    PERF_WINDOW *w = &windows[window_next];
    window_next = (window_next + 1) % PERF_WINDOWS;
    *w = (PERF_WINDOW){ .end_ms = now | 1,  // never 0 (none)
                        .cpu = percent_x10(busy, elapsed),
                        .dpc = percent_x10(dpc - acc.dpc, elapsed),
                        .isr = percent_x10(isr - acc.isr, elapsed),
                        .gpu = percent_x10(acc.any, acc.samples),
                        .gpu_front = percent_x10(acc.front, acc.samples),
                        .gpu_back = percent_x10(acc.back, acc.samples),
                        .fps_x10 = (unsigned short)(elapsed ? acc.flips * 10000u / elapsed : 0),
                        .frame_avg_x10 = (unsigned short)(acc.flips ? acc.frame_sum / acc.flips : 0),
                        .frame_max_x10 = (unsigned short)acc.frame_max };
    u32 net[4] = { 0 };
    if (netcore) {
        net_now(net);
        unsigned long *rates[4] = { &w->net_down, &w->net_up, &w->title_down, &w->title_up };
        for (int i = 0; i < 4 && elapsed; i++) *rates[i] = div64((unsigned long long)(net[i] - acc.net[i]) * 1000, elapsed);
        w->network = netcore->up() != 0;
    }
    acc = (typeof(acc)){ .start_ms = now, .idle = idle, .dpc = dpc, .isr = isr, .net = { net[0], net[1], net[2], net[3] } };
}

static VOID NTAPI tick(PKDPC dpc, PVOID context, PVOID argument1, PVOID argument2)
{
    (void)dpc, (void)context, (void)argument1, (void)argument2;
    // The overlay's own frames (60 a second) are not the title's: nothing is
    // counted while it is open, and a new second starts once it closes (the box
    // waits for it).
    static bool was_open;
    if (menu_open()) {
        was_open = true;
        return;
    }
    u32 now = now_ms();
    if (was_open) {
        was_open = flip_seen = false;
        close_window(now, THREAD_KERNEL_TIME(prcb->idle_thread), prcb->dpc_time, prcb->interrupt_time);
        for (int i = 0; i < PERF_WINDOWS; i++) windows[i].end_ms = 0;
    }
    u32 status = PGRAPH_STATUS;
    acc.samples++;
    acc.any += !!(status & GPU_ANY), acc.front += !!(status & GPU_FRONT), acc.back += !!(status & GPU_BACK);

    // A frame: a present (the WRITE counter); a title whose counter has not
    // moved for a second (none of D3D's flips): the address shown changing.
    u32 write = PGRAPH_SURFACE & SURFACE_WRITE_3D, shown = PCRTC_START, c = counter();
    bool presented = write != last_write, flipped = shown != last_start;
    last_write = write, last_start = shown;
    if (presented) write_quiet = 0;
    else if (write_quiet < 1000) write_quiet++;
    if (presented || (flipped && write_quiet >= 1000)) {
        if (flip_seen) {
            u32 ms_x10 = (c - last_flip) / counter_per_100us;
            if (ms_x10 > 0xFFFF) ms_x10 = 0xFFFF;
            frames[frame_next].end_ms = now_ms(), frames[frame_next].ms_x10 = (unsigned short)ms_x10;
            frame_next = (frame_next + 1) % PERF_FRAMES;
            acc.flips++, acc.frame_sum += ms_x10;
            if (ms_x10 > acc.frame_max) acc.frame_max = ms_x10;
        }
        flip_seen = true, last_flip = c;
    }

    if (now - acc.start_ms >= WINDOW_MS)
        close_window(now, THREAD_KERNEL_TIME(prcb->idle_thread), prcb->dpc_time, prcb->interrupt_time);
}

// --- \Device\Perf (api.h) ----------------------------------------------------------------

bool perf_window(unsigned long ms, PERF_WINDOW *out)
{
    bool found = false;
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    for (u32 i = 0; i < PERF_WINDOWS; i++) {  // newest first
        const PERF_WINDOW *w = &windows[(window_next + PERF_WINDOWS - 1 - i) % PERF_WINDOWS];
        if (!w->end_ms) break;
        if (ms && (int)(w->end_ms - ms) > 0) continue;
        *out = *w, found = true;
        break;
    }
    KfLowerIrql(irql);
    if (!found) return false;
    MM_STATISTICS memory = { .Length = sizeof memory };  // now, not the window's: it changes slowly
    if (NT_SUCCESS(MmQueryStatistics(&memory))) {
        out->ram_total_mb = (unsigned short)(memory.TotalPhysicalPages / 256);
        out->ram_used_mb = (unsigned short)((memory.TotalPhysicalPages - memory.AvailablePages) / 256);
    }
    return true;
}

static unsigned long perf_frames(unsigned long ms, unsigned short *out, unsigned long max)
{
    if (max > PERF_FRAMES) max = PERF_FRAMES;
    unsigned long n = 0;
    unsigned short back[PERF_FRAMES];  // newest first
    bool started = !ms;
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    for (u32 i = 0; i < PERF_FRAMES && n < max; i++) {
        u32 k = (frame_next + PERF_FRAMES - 1 - i) % PERF_FRAMES;
        if (!frames[k].end_ms) break;
        if (!started && (int)(frames[k].end_ms - ms) > 0) continue;
        started = true, back[n++] = frames[k].ms_x10;
    }
    KfLowerIrql(irql);
    for (unsigned long i = 0; i < n; i++) out[i] = back[n - 1 - i];
    return n;
}

static const PERF table = { PERF_VERSION, perf_window, perf_frames };
static DRIVER_OBJECT driver;
#define FILE_DEVICE_UNKNOWN_ 0x22
#define DO_DEVICE_INITIALIZING_ 0x10

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    (void)device;
    *(volatile NTSTATUS *)((u8 *)irp + 0x10) = (NTSTATUS)0xC0000010L;  // IoStatus, as netcore does
    *(volatile ULONG *)((u8 *)irp + 0x14) = 0;
    IofCompleteRequest(irp, 0);
    return (NTSTATUS)0xC0000010L;
}

static bool publish(void)
{
    for (int i = 0; i < 0xE; i++) driver.MajorFunction[i] = dispatch;
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, PERF_DEVICE);
    if (!NT_SUCCESS(IoCreateDevice(&driver, sizeof(const PERF *), &name, FILE_DEVICE_UNKNOWN_, FALSE, &device)))
        return false;
    *(const PERF **)device->DeviceExtension = &table;
    device->Flags &= ~DO_DEVICE_INITIALIZING_;
    return true;
}

// --- the overlay's PERF tab ----------------------------------------------------------------

static const OVERLAY *overlay;
bool menu_open(void) { return overlay && overlay->paused_ms(); }

volatile bool osd_on;
volatile u32 osd_corner = CORNER_BOTTOM;
volatile u32 osd_overscan;
static volatile bool changed;  // on the tab, not saved yet
static volatile u32 changed_ms;

// By corner (CORNER_*): shown on the tab, and PERF_CORNER's values.
static const char *const corner_names[4] = { "top left", "top right", "bottom left", "bottom right" };
static const char *const corner_values[4] = { "TopLeft", "TopRight", "BottomLeft", "BottomRight" };

void settings_save(void)
{
    if (!changed || (menu_open() && KeTickCount - changed_ms < 1000)) return;
    changed = false;  // before they are read: a change now is saved next time
    char overscan[12];
    put_number(overscan, osd_overscan);
    const INI_SETTING settings[] = { { "PERF_OSD", osd_on ? "True" : "False" },
                                     { "PERF_CORNER", corner_values[osd_corner] },
                                     { "PERF_OVERSCAN", overscan } };
    if (!ini_save(settings, sizeof settings / sizeof *settings)) note("settings NOT saved in plugins.ini");
}

char *put(char *out, const char *s)
{
    while ((*out = *s++)) out++;
    return out;
}

char *put_number(char *out, u32 v)
{
    char digits[10];
    int n = 0;
    do digits[n++] = (char)('0' + v % 10), v /= 10; while (v);
    while (n) *out++ = digits[--n];
    *out = 0;
    return out;
}

char *put_tenths(char *out, u32 v_x10)
{
    out = put_number(out, v_x10 / 10);
    *out++ = '.';
    return put_number(out, v_x10 % 10);
}

char *put_rate(char *out, u32 bytes_s)
{
    return bytes_s < 1000000 ? put(put_number(out, (bytes_s + 500) / 1000), " KB/s") : put(put_tenths(out, bytes_s / 100000), " MB/s");
}

static void percent(char *out, u32 v_x10) { put(put_tenths(out, v_x10), " %"); }
static void millis(char *out, u32 v_x10) { put(put_tenths(out, v_x10), " ms"); }

enum { ROW_BOX, ROW_CORNER, ROW_OVERSCAN };  // the active rows, first on the tab

static unsigned long fill(void *context, OVERLAY_ROW *rows, unsigned long max)
{
    (void)context;
    if (max < 17) return 0;
    // The title's last second before the pause, not the overlay's: taken at
    // the first fill of each pause and kept (the ring holds only PERF_WINDOWS
    // seconds, all after the pause once the menu has been open that long).
    static PERF_WINDOW w;
    static u32 taken_for;
    static bool have;
    u32 paused = overlay->paused_ms();
    if (!paused || paused != taken_for) taken_for = paused, have = perf_window(paused, &w);
    unsigned long n = 0;
    rows[n].name = "On-screen box", put(rows[n].value, osd_on ? "on" : "off"), rows[n].active = true;
    rows[n++].hint = "[A] figures in a corner while the game runs";  // ROW_BOX
    rows[n].name = "Box position", put(rows[n].value, corner_names[osd_corner]), rows[n].active = true;
    rows[n++].hint = "Left / right: the corner the box is in";  // ROW_CORNER
    rows[n].name = "Box overscan", put(put_number(rows[n].value, osd_overscan), " %"), rows[n].active = true;
    rows[n++].hint = "Left / right: moves the box in, for a\nscreen that cuts off the edges";  // ROW_OVERSCAN
    if (!have) {
        rows[n].name = "Figures", put(rows[n].value, "none yet");
        return n + 1;
    }
    static const char *const hint_cpu = "Busy share of the CPU in the second before\nthe overlay opened";
    static const char *const hint_gpu = "Share of 1 ms samples the GPU was busy\n(front end: vertices; back end: pixels)";
    rows[n].name = "CPU", percent(rows[n].value, w.cpu), rows[n++].hint = hint_cpu;
    rows[n].name = "  DPCs", percent(rows[n].value, w.dpc), rows[n++].hint = "Deferred procedure calls: drivers,\nplugins' timers (part of CPU)";
    rows[n].name = "  Interrupts", percent(rows[n].value, w.isr), rows[n++].hint = "Interrupt handlers (part of CPU)";
    rows[n].name = "GPU", percent(rows[n].value, w.gpu), rows[n++].hint = hint_gpu;
    rows[n].name = "  Front end", percent(rows[n].value, w.gpu_front), rows[n++].hint = hint_gpu;
    rows[n].name = "  Back end", percent(rows[n].value, w.gpu_back), rows[n++].hint = hint_gpu;
    rows[n].name = "FPS", put_tenths(rows[n].value, w.fps_x10), rows[n++].hint = "Flips of the picture shown";
    rows[n].name = "Frame time", millis(rows[n].value, w.frame_avg_x10), rows[n++].hint = "Average time between flips";
    rows[n].name = "Worst frame", millis(rows[n].value, w.frame_max_x10), rows[n++].hint = "Longest time between flips";
    if (w.network) {
        static const char *const hint_net = "All of the console's network traffic:\nnetiso, the game, other plugins";
        static const char *const hint_title = "The game's own part: system link,\nonline play";
        rows[n].name = "Download", put_rate(rows[n].value, w.net_down), rows[n++].hint = hint_net;
        rows[n].name = "  Game's part", put_rate(rows[n].value, w.title_down), rows[n++].hint = hint_title;
        rows[n].name = "Upload", put_rate(rows[n].value, w.net_up), rows[n++].hint = hint_net;
        rows[n].name = "  Game's part", put_rate(rows[n].value, w.title_up), rows[n++].hint = hint_title;
    }
    rows[n].name = "RAM used";
    put(put(put_number(put(put_number(rows[n].value, w.ram_used_mb), " / "), w.ram_total_mb), " MB"), "");
    rows[n++].hint = "Now: the overlay's own memory included";
    return n;
}

static void adjust(void *context, unsigned long row, int step)
{
    (void)context;
    static const u8 around[4] = { 0, 1, 3, 2 };  // clockwise from the top left; its own inverse
    if (row == ROW_BOX) osd_on = !osd_on;
    else if (row == ROW_CORNER) osd_corner = around[(around[osd_corner] + step) & 3];
    else if (row == ROW_OVERSCAN) {
        u32 to = osd_overscan + (u32)step;  // below 0 wraps to a large one
        if (to > OVERSCAN_MAX) return;
        osd_overscan = to;
    } else return;
    changed_ms = KeTickCount, changed = true;
}

static void press(void *context, unsigned long row)
{
    if (row == ROW_OVERSCAN && osd_overscan == OVERSCAN_MAX) adjust(context, row, -OVERSCAN_MAX);  // A goes round
    else adjust(context, row, 1);
}

static OVERLAY_TAB tab = { "PERF", OVERLAY_ICON_CONSOLE, NULL, fill, press, adjust, NULL, 0, NULL };

static void title_loaded(void)
{
    if ((overlay = overlay_find())) overlay->add_tab(&tab);
}

// --- loading -----------------------------------------------------------------------------

// The network figures need netcore to run the NIC, also in a title nothing
// else brings it up for. Only with a link: without one netcore's init (and
// PhyInitialize in it) waits seconds for it. Reading the link resets nothing;
// a few reads, as the PHY's link bit reports an earlier loss once.
static void network_start(void)
{
    if (netcore->up()) return;
    u32 start = now_ms();
    bool link = false;
    for (int i = 0; i < 5 && !link; i++) {
        if (i) KeStallExecutionProcessor(10000);
        link = PhyGetLinkState(TRUE) & XNET_ETHERNET_LINK_ACTIVE;
    }
    int result = link ? netcore->init() : -1;
    note("network: %s, %u ms", !link ? "no link, left alone" : result ? "NOT started" : "started", now_ms() - start);
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    u32 self, pointer;
    __asm__ volatile("movl %%fs:0x1C, %0\n movl %%fs:0x20, %1" : "=r"(self), "=r"(pointer));
    if (pointer != self + 0x28) return STATUS_UNSUCCESSFUL;  // not the KPCR layout this knows
    prcb = (volatile PRCB *)pointer;
    if (!prcb->idle_thread) return STATUS_UNSUCCESSFUL;
    u32 frequency = (u32)KeQueryPerformanceFrequency();
    counter_per_100us = frequency / 10000 ? frequency / 10000 : 1;
    char *ini = ini_load();
    osd_on = ini_bool(ini, "PERF_OSD", false);
    ULONG corner;
    if (ini_choice(ini_value(ini, "PERF_CORNER"), corner_values, 4, &corner)) osd_corner = corner;
    ULONG overscan;
    if (ini_number(ini_value(ini, "PERF_OVERSCAN"), &overscan)) osd_overscan = overscan < OVERSCAN_MAX ? overscan : OVERSCAN_MAX;
    ini_free(ini);
    if (!publish()) return STATUS_UNSUCCESSFUL;
    titlehook_install(info, title_loaded);  // the tab only; the figures run without it

    netcore = netcore_find();  // loaded before perf, by name
    if (netcore && osd_on) network_start();  // before the title's own network stack starts
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    if (netcore) net_now(acc.net);
    acc.start_ms = now_ms(), acc.idle = THREAD_KERNEL_TIME(prcb->idle_thread);
    acc.dpc = prcb->dpc_time, acc.isr = prcb->interrupt_time;
    last_start = PCRTC_START, last_write = PGRAPH_SURFACE & SURFACE_WRITE_3D;
    KfLowerIrql(irql);
    KeInitializeDpc(&timer_dpc, tick, NULL);
    KeInitializeTimerEx(&timer, NotificationTimer);
    LARGE_INTEGER due = { .QuadPart = -10000 };
    KeSetTimerEx(&timer, due, 1, &timer_dpc);
    osd_start();
    return STATUS_SUCCESS;
}
