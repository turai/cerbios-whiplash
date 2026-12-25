// overlay: the in-game menu. Guide (a DualSense's PS button), or Back+White
// held for a second, pauses the title and shows the menu over its picture
// (menu.c; drawn by gpu.dll in view.c, else painted by the CPU); B resumes
// the title. Other plugins add items and tabs through \Device\Overlay (api.h).
#include "overlay.h"
#include "../plugin.h"
#include "../titlehook.h"
#include "../ini.h"
#include "../usbpad/api.h"

#define POLL_MS 16
#define READY_TRIES 100  // ms at most
#define RETRIES 3      // openings the GPU did not draw
#define RETRY_MS 120   // the title runs in between
#define SETTLED_MS 42  // longer than two refreshes, at 50 Hz too
#define SETTLE_LIMIT_MS 200
#define HOLD_POLLS 60  // ~1 s of Back+White
#define GAP_POLLS 10   // ~160 ms without it ends a hold
#define MAX_KNOWN 64
#define MAX_SUSPENDED 64

int _fltused;  // the compiler's marker for x87 use (no C runtime here)

// --- which threads are the title's --------------------------------------------

// Every thread that existed when the title's XBE was about to start, except
// the one starting it: kernel and plugin threads, never suspended.
// By creation time too: a known one may end (crashlog's), and a title's
// thread come to lie at its address.
static struct { PKTHREAD thread; LONGLONG created; } known[MAX_KNOWN];
static u32 known_count;
static PKTHREAD suspended[MAX_SUSPENDED];
static u32 suspended_count;

static PLIST_ENTRY thread_list(void)
{
    return &KeGetCurrentThread()->ApcState.Process->ThreadListHead;
}

static LONGLONG created(PKTHREAD thread)
{
    return CONTAINING_RECORD(thread, ETHREAD, Tcb)->CreateTime.QuadPart;
}

static void title_starting(void)
{
    PKTHREAD self = KeGetCurrentThread();
    KIRQL irql = KfRaiseIrql(DISPATCH_LEVEL);
    known_count = 0;
    PLIST_ENTRY head = thread_list();
    for (PLIST_ENTRY e = head->Flink; e != head && known_count < MAX_KNOWN; e = e->Flink) {
        PKTHREAD thread = CONTAINING_RECORD(e, KTHREAD, ThreadListEntry);
        if (thread == self) continue;
        known[known_count].thread = thread;
        known[known_count++].created = created(thread);
    }
    KfLowerIrql(irql);
    clock_hook();
}

static bool is_known(PKTHREAD thread)
{
    for (u32 i = 0; i < known_count; i++)
        if (known[i].thread == thread && known[i].created == created(thread)) return true;
    return false;
}

static void suspend_title(void)
{
    PKTHREAD self = KeGetCurrentThread();
    KIRQL irql = KfRaiseIrql(DISPATCH_LEVEL);
    suspended_count = 0;
    PLIST_ENTRY head = thread_list();
    for (PLIST_ENTRY e = head->Flink; e != head && suspended_count < MAX_SUSPENDED; e = e->Flink) {
        PKTHREAD thread = CONTAINING_RECORD(e, KTHREAD, ThreadListEntry);
        if (thread == self || browse_thread(thread) || is_known(thread) || thread->HasTerminated) continue;
        KeSuspendThread(thread);
        suspended[suspended_count++] = thread;
    }
    KfLowerIrql(irql);
}

/* The title's GetTickCount (XAPI reads KeTickCount, every XDK) skips the
 * time it was paused: the counter goes back by it before the title runs.
 * Whole 32 ms only: the clock interrupt checks timer list KeTickCount & 31
 * each millisecond (kernel 0x8002123C), so the lists stay on time; the
 * expiry DPC (0x800217AE) takes a step back as "scan all 32". Interrupt and
 * system time (the kernel's timers, the clock) are not touched. The
 * performance counter: clock.c. */
static void hide_pause(u32 paused_at)
{
    u32 back = (KeTickCount - paused_at) & ~31u;
    if (back) __asm__ volatile("lock subl %1, %0" : "+m"(KeTickCount) : "r"(back) : "memory");
    clock_go_on();
    note("title's tick count back %u ms", back);
}

static void resume_title(void)
{
    u32 n = suspended_count;
    suspended_count = 0;  // they may end from here on (title_at_rest)
    for (u32 i = 0; i < n; i++) KeResumeThread(suspended[i]);
}

/* Whether the title is paused and its threads really stand still. One in a critical
 * region of the kernel, such as mounting a partition, goes on to the end of it
 * first. That end is one step before the partition is unlocked (IopMountVolume,
 * 3.1.0: 0x8001D8A0): who waits for it now waits until the title runs again. */
bool title_at_rest(void)
{
    KIRQL irql = KfRaiseIrql(DISPATCH_LEVEL);
    bool rest = suspended_count != 0;
    for (u32 i = 0; i < suspended_count; i++)
        if (suspended[i]->KernelApcDisable) rest = false;
    KfLowerIrql(irql);
    return rest;
}

// --- the menu ---------------------------------------------------------------

void sleep_ms(u32 ms)
{
    LARGE_INTEGER interval = { .QuadPart = -(LONGLONG)ms * 10000 };
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static const USBPAD *usb;
static bool pause_with_start;
static volatile u32 paused_interrupt_ms;  // api.h paused_ms

static u32 interrupt_ms(void)  // KeQueryInterruptTime / 10^4 (divl: no 64-bit division helper)
{
    ULONGLONG t = KeQueryInterruptTime();
    u32 q, r;
    __asm__("divl %4" : "=a"(q), "=d"(r) : "a"((u32)t), "d"((u32)(t >> 32)), "rm"(10000u));
    (void)r;
    return q;
}

static unsigned long overlay_paused_ms(void) { return paused_interrupt_ms; }

/* Pauses the title, but not in the middle of a primitive: the GPU refuses all
 * our state then, and the menu's buffer showed old memory (.29, 2026-12-23:
 * about one opening in 100 of the dash). */
static void pause_title(void)
{
    const GPU *gpu = gpu_find();
    u32 tries = 0;
    for (suspend_title(); gpu && !gpu->Ready() && tries < READY_TRIES; suspend_title()) {
        resume_title();
        sleep_ms(1);
        tries++;
    }
    if (tries) note("the title was in the middle of a primitive: paused after %u more tries", tries);
}

/* Waits until the title's last flips are on screen. Flips it has already ordered
 * still land at vertical blanks while it is paused (their drawing is done, see
 * Ready): with three buffers up to two, at 30 fps two refreshes apart. One that came
 * later would put the title's picture over the menu for a moment. And the overlay
 * shows the picture it finds here again when it closes: it would be an older one,
 * the buffer the title draws its next frame into. By time, as xemu has no real
 * raster. The limit is for a title that flips from an interrupt, which goes on. */
static void wait_last_flip(void)
{
    u32 start = KeTickCount, since = start, picture = screen_start();
    while (KeTickCount - since < SETTLED_MS && KeTickCount - start < SETTLE_LIMIT_MS) {
        sleep_ms(1);
        u32 now = screen_start();
        if (now != picture) picture = now, since = KeTickCount;
    }
}

/* While the title runs this thread goes before all of its threads: a title that
 * keeps the processor busy at a raised priority (Unreal Championship 2's campaign
 * video, minutes long) left a normal one no time to see Guide. It sleeps between
 * its looks. With the title paused it is a normal thread again, like the other
 * plugins' the menu needs. */
static void go_first(bool on)
{
    PKTHREAD self = KeGetCurrentThread();
    KeSetPriorityThread(self, on ? LOW_REALTIME_PRIORITY : self->BasePriority);
}

// Called and left with go_first(true).
static void open_menu(void)
{
    if (pause_with_start) {  // let the game pause itself first (it may also mute)
        usb->hold(PAD_START);
        sleep_ms(100);
        usb->hold(0);
        sleep_ms(400);
    }
    usb->mute(true);
    // The mode cannot change while a title runs: found once per title start.
    static Screen screen;
    static bool found;
    // Should the GPU still refuse all we draw, the title gets a few frames to
    // run, and the menu is opened again.
    for (int left = RETRIES;; left--) {
        pause_title();
        go_first(false);
        clock_pause();
        sound_off();
        paused_interrupt_ms = interrupt_ms() | 1;  // never 0 (running)
        u32 paused_at = KeTickCount;
        wait_last_flip();
        note("open: %u title threads suspended", suspended_count);
        if (!found) found = screen_find(&screen);
        if (found) screen_current(&screen);  // not a back buffer half drawn
        bool done = true;
        if (found) {
            done = menu_run(usb, &screen, left > 0);
        } else {
            note("no usable picture on screen");
            while (!pad_buttons(usb).b) sleep_ms(POLL_MS);
            while (pad_buttons(usb).any) sleep_ms(POLL_MS);
        }
        if (launch_leaving()) launch_go();  // the title stays paused: its disc may be gone
        hide_pause(paused_at);
        sound_on();
        go_first(true);
        resume_title();
        paused_interrupt_ms = 0;
        if (done) break;
        note("the GPU did not draw the menu: again");
        sleep_ms(RETRY_MS);
    }
    usb->mute(false);
    note("closed");
}

// The low-memory menu's pictures (menu_bake): made while the dashboard runs,
// where memory is free, below its threads. Opening the menu goes first.
#define BAKE_AFTER_MS 20000  // the dashboard has started and the disks are mounted
#define BAKE_AGAIN_MS 5000
static bool wants_menu(void) { return usb && pad_buttons(usb).open; }

static void bake(void)
{
    static u32 next;
    static bool done;
    if (done) return;
    if (!next) next = KeTickCount + BAKE_AFTER_MS;
    if ((int)(KeTickCount - next) < 0 || disk_mounting()) return;
    if (!launch_in_dashboard()) {
        done = true;
        return;
    }
    go_first(false);
    LONG before = KeSetBasePriorityThread(KeGetCurrentThread(), -2);
    done = !menu_bake(wants_menu);
    KeSetBasePriorityThread(KeGetCurrentThread(), before);
    go_first(true);
    next = KeTickCount + BAKE_AGAIN_MS;
}

static VOID NTAPI watch(PVOID context)
{
    (void)context;
    u32 held = 0, gap = 0;
    bool armed = true;
    go_first(true);
    for (;;) {
        sleep_ms(POLL_MS);
        if (!usb) {
            if (!(usb = usbpad_find())) continue;
            note("usbpad found");
        }
        Buttons buttons = pad_buttons(usb);
        if (!buttons.open) bake();
        // A held combo can flicker (xemu's Hunter mapping drops White every
        // other report): only a gap longer than GAP_POLLS starts over.
        if (!buttons.open) {
            if (++gap > GAP_POLLS) held = 0, armed = true;
            else if (held) held++;  // the second keeps running through a flicker
            continue;
        }
        gap = 0;
        bool guide = false;
        for (int p = 0; p < USBPAD_PLAYERS; p++) guide |= usb->pads[p].guide;
        if (armed && (guide || ++held >= HOLD_POLLS)) {
            armed = false;
            held = 0;
            open_menu();
        }
    }
}

// --- \Device\Overlay (api.h) --------------------------------------------------

static const OVERLAY table = { OVERLAY_VERSION, overlay_add, overlay_add_tab, overlay_add_icon, overlay_paused_ms, menu_close };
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

static void publish(void)
{
    for (int i = 0; i < 0xE; i++) driver.MajorFunction[i] = dispatch;
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, OVERLAY_DEVICE);
    if (!NT_SUCCESS(IoCreateDevice(&driver, sizeof(const OVERLAY *), &name, FILE_DEVICE_UNKNOWN_, FALSE, &device))) {
        note("IoCreateDevice failed: plugins cannot add switches");
        return;
    }
    *(const OVERLAY **)device->DeviceExtension = &table;
    device->Flags &= ~DO_DEVICE_INITIALIZING_;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;

    static const char *const needed[] = { DASH_DATA "settings3.xip", DASH_DATA "mainmenu5.xip", FONT_HEAD, FONT_BODY };
    for (u32 i = 0; i < sizeof needed / sizeof *needed; i++) {
        if (!file_exists(needed[i])) {
            note("no stock 5960 dash files (%s): not loaded", needed[i]);
            return STATUS_UNSUCCESSFUL;
        }
    }
    menu_init();
    launch_init(info->kexport(49), info->kexport(166));  // HalReturnToFirmware, MmAllocateContiguousMemoryEx
    pause_with_start = ini_flag("OVERLAY_PAUSE_START");
    if (!titlehook_install(info, title_starting)) {
        note("unknown Cerbios build: not loaded");
        return STATUS_UNSUCCESSFUL;
    }
    publish();
    HANDLE thread;
    if (NT_SUCCESS(PsCreateSystemThread(&thread, NULL, watch, NULL, FALSE))) NtClose(thread);
    note("at %x, pause with Start %s", (u32)info->base, pause_with_start ? "on" : "off");
    return STATUS_SUCCESS;
}
