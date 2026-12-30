// usbpad: see usbpad.h. Sets things up at title start: traps USB0's register
// page, takes the real controller, hooks KeConnectInterrupt (the title's USB
// interrupt is recorded, not connected: usbpad raises it), starts the 1 ms
// timer and the thread that finds devices.
#include "usbpad.h"
#include "../plugin.h"
#include "../titlehook.h"
#include "../netcore/netcore.h"

Pad pads[PLAYERS];

// --- for the overlay (api.h) -------------------------------------------------

#include "api.h"
#include "../ini.h"
_Static_assert(sizeof(Pad) == sizeof(USBPAD_PAD), "Pad is USBPAD_PAD");

static volatile u8 held;      // digital buttons added to every report
volatile bool muted;          // the title sees idle pads, and none come or go (vohci_ports_changed)
static volatile u32 changes;  // bumped by hold/mute, part of the serial

// The add-on (api.h version 5: padmacro) and the reports as it left them.
static const USBPAD_ADDON *volatile addon;
static struct { bool valid; u8 report[20]; u32 serial; } shaped[PLAYERS];

u32 title_report(int player, u8 *report)
{
    const Pad *pad = &pads[player];
    if (report) {
        const u8 *from = shaped[player].valid ? shaped[player].report : pad->report;
        for (int i = 0; i < 20; i++) report[i] = from[i];
        if (muted) for (int i = 2; i < 20; i++) report[i] = 0;  // buttons and sticks (0 is centre)
        report[2] |= held;
    }
    return pad->report_serial + shaped[player].serial + changes * 0x10000u;
}

static void hold(u8 digital) { held = digital; changes++; }
static void mute(bool on);  // with the rumble, below

/* Every ms, interrupts off: the add-on's turn. Its report has a serial of its
 * own: autofire changes it while the pad sends nothing new. */
static void shape_report(int player, u32 ms)
{
    const USBPAD_ADDON *a = addon;
    if (!a) return;
    bool give = pads[player].present && !muted;
    u8 report[20];
    for (int i = 0; i < 20; i++) report[i] = pads[player].report[i];
    a->report(player, give ? report : NULL, ms);
    bool same = shaped[player].valid == give;
    for (int i = 0; i < 20 && give; i++) {
        same &= shaped[player].report[i] == report[i];
        shaped[player].report[i] = report[i];
    }
    shaped[player].valid = give;
    if (!same) shaped[player].serial++;
}

static bool set_addon(const USBPAD_ADDON *a)
{
    if (addon) return false;
    addon = a;
    return true;
}

const USBPAD_ADDON *pad_addon(void) { return addon; }

// --- rumble: the title's, and pulses over it (api.h version 5) ------------------

#define PULSE_ON_MS 140
#define PULSE_OFF_MS 120

static const u8 still[6] = { 0, 6 };
static u8 title_wants[PLAYERS][6] = { { 0, 6 }, { 0, 6 }, { 0, 6 }, { 0, 6 } };  // the title's last rumble, whatever the pad does
static struct {
    u8 steps;      // on and off ones left; 0: the title's rumble goes to the pad
    u32 due;       // when the next one starts
} pulses[PLAYERS];
static u32 clock_ms;  // tick's, as add-ons get it

static void set_rumble(int player, const u8 *data)
{
    for (int i = 0; i < 6; i++) pads[player].rumble[i] = data[i];
    pads[player].rumble_serial++;
}

void title_rumble(int player, const u8 *data)
{
    for (int i = 0; i < 6; i++) title_wants[player][i] = data[i];
    if (!pulses[player].steps && !muted) set_rumble(player, data);
}

/* The overlay pauses the title, which then cannot stop a rumble it has started:
 * the pad shook until the menu was closed (NFSU2 on .27, 2026-12-24). So
 * the motors rest while the title is muted, and get what it wants after. */
static void mute(bool on)
{
    u32 saved = mmio_interrupts_off();
    bool was = muted;
    muted = on;
    changes++;
    for (int p = 0; p < PLAYERS && was != on; p++) {
        const u8 *w = title_wants[p];
        if (!pulses[p].steps && (w[2] | w[3] | w[4] | w[5])) set_rumble(p, on ? still : w);
    }
    mmio_interrupts_restore(saved);
    if (!on) vohci_ports_changed();
}

static void pulse(int player, int count)
{
    if (player < 0 || player >= PLAYERS || count < 1 || count > 10) return;
    u32 saved = mmio_interrupts_off();
    pulses[player].steps = (u8)(2 * count);
    pulses[player].due = clock_ms;
    mmio_interrupts_restore(saved);
}

static void pulse_run(int player, u32 ms)
{
    static const u8 on[6] = { 0, 6, 0, 0xC0, 0, 0xC0 };
    if (!pulses[player].steps || (int)(ms - pulses[player].due) < 0) return;
    u8 left = --pulses[player].steps;
    set_rumble(player, left & 1 ? on : left || muted ? still : title_wants[player]);
    pulses[player].due = ms + (left & 1 ? PULSE_ON_MS : PULSE_OFF_MS);
}

// --- voice (api.h version 2: voicepad) ----------------------------------------

const USBPAD_VOICE *volatile voice;
volatile bool mute_lights[PLAYERS];

static void set_voice(const USBPAD_VOICE *provider)
{
    u32 saved = mmio_interrupts_off();
    voice = provider;
    mmio_interrupts_restore(saved);
    note(provider ? "voice: provider in" : "voice: provider gone");
}

static void communicator(int player, bool on)
{
    if (player < 0 || player >= PLAYERS || on == vohci_communicator_in(player)) return;
    vohci_communicator(player, on);
    note("player %u: Communicator %s", (ULONG)((player + 2) & 3) + 1, on ? "in" : "out");
}

static void mute_light(int player, bool on)
{
    if (player >= 0 && player < PLAYERS) mute_lights[player] = on;
}

static const USBPAD table = { USBPAD_VERSION, (const volatile USBPAD_PAD *)pads, hold, mute,
                              set_voice, communicator, mute_light, tab_voice_level, set_addon, pulse };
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
    RtlInitAnsiString(&name, USBPAD_DEVICE);
    if (!NT_SUCCESS(IoCreateDevice(&driver, sizeof(const USBPAD *), &name, FILE_DEVICE_UNKNOWN_, FALSE, &device))) {
        note("IoCreateDevice failed: no overlay input");
        return;
    }
    *(const USBPAD **)device->DeviceExtension = &table;
    device->Flags &= ~DO_DEVICE_INITIALIZING_;
}

// --- log --------------------------------------------------------------------

#define LOG_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\usbpad.log"
#define LOG_KEEP_BYTES 65536
#define FILE_OPEN_IF_ 3
#define FILE_OVERWRITE_IF_ 5

static bool log_started;

static void put(char *line, ULONG *used, ULONG capacity, char c)
{
    if (*used + 1 < capacity) line[(*used)++] = c;
}

static void put_number(char *line, ULONG *used, ULONG capacity, ULONG value, ULONG base, int width)
{
    char digits[12];
    int count = 0;
    do digits[count++] = "0123456789abcdef"[value % base]; while ((value /= base) && count < 12);
    while (count < width && count < 12) digits[count++] = '0';
    while (count) put(line, used, capacity, digits[--count]);
}

static bool open_log(HANDLE *file, ULONG disposition)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    RtlInitAnsiString(&name, LOG_FILE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return NT_SUCCESS(NtCreateFile(file, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &io, NULL,
                                   FILE_ATTRIBUTE_NORMAL, 3 /* shared: two threads may log at once */, disposition,
                                   FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE));
}

void note(const char *text, ...)
{
    char line[160];
    ULONG used = 0;
    const char *prefix = "usbpad: ";
    while (*prefix) put(line, &used, sizeof line, *prefix++);
    __builtin_va_list args;
    __builtin_va_start(args, text);
    for (; *text; text++) {
        if (*text != '%') {
            put(line, &used, sizeof line, *text);
            continue;
        }
        int width = 0;
        while (*++text >= '0' && *text <= '9') width = width * 10 + *text - '0';
        if (*text == 's') {
            for (const char *s = __builtin_va_arg(args, const char *); s && *s; s++) put(line, &used, sizeof line, *s);
        } else if (*text == 'u') {
            put_number(line, &used, sizeof line, __builtin_va_arg(args, ULONG), 10, width);
        } else if (*text == 'x') {
            put_number(line, &used, sizeof line, __builtin_va_arg(args, ULONG), 16, width);
        } else {
            break;
        }
    }
    __builtin_va_end(args);
    put(line, &used, sizeof line, '\n');
    line[used] = 0;
    DbgPrint("%s", line);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    HANDLE file;
    IO_STATUS_BLOCK io;
    if (!open_log(&file, FILE_OPEN_IF_)) return;
    if (!log_started) {
        FILE_STANDARD_INFORMATION standard;
        if (NT_SUCCESS(NtQueryInformationFile(file, &io, &standard, sizeof standard, FileStandardInformation)) &&
            standard.EndOfFile.QuadPart > LOG_KEEP_BYTES) {
            NtClose(file);
            if (!open_log(&file, FILE_OVERWRITE_IF_)) return;
        }
        log_started = true;
    }
    LARGE_INTEGER end = { .QuadPart = -1 };
    NtWriteFile(file, NULL, NULL, NULL, &io, line, used, &end);
    NtFlushBuffersFile(file, &io);  // on disk now: a reboot drops what is still cached (lost a hang line, 2026-12-16)
    NtClose(file);
}

// --- pads -------------------------------------------------------------------

void pad_attach(int player)
{
    u32 saved = mmio_interrupts_off();
    // A new pad to the title: what it wanted from the last one is over.
    for (int i = 0; i < 6; i++) pads[player].rumble[i] = title_wants[player][i] = still[i];
    pads[player].present = true;
    mmio_interrupts_restore(saved);
    vohci_ports_changed();
}

void pad_detach(int player)
{
    u32 saved = mmio_interrupts_off();
    pads[player].present = false;
    mmio_interrupts_restore(saved);
    vohci_ports_changed();
}

// --- the 1 ms timer ---------------------------------------------------------

static KTIMER timer;
static KDPC timer_dpc;

static VOID NTAPI tick(PKDPC dpc, PVOID context, PVOID argument1, PVOID argument2)
{
    (void)dpc; (void)context; (void)argument1; (void)argument2;
    host_poll();
    btpad_poll();
    u32 saved = mmio_interrupts_off();
    clock_ms = (u32)(KeQueryInterruptTime() / 10000);
    for (int p = 0; p < PLAYERS; p++) shape_report(p, clock_ms), pulse_run(p, clock_ms);
    mmio_interrupts_restore(saved);
    vohci_run();
}

// --- KeConnectInterrupt -----------------------------------------------------

// The title's OHCD connects IRQ 1 itself. usbpad owns the real controller
// (and polls it), so the title's connect is recorded and answered with
// success; vohci raises it. Other interrupts go on to whoever was hooked
// before (netcore) or the kernel.
#define KE_CONNECT_INTERRUPT 98
static const u8 connect_prologue[5] = { 0x55, 0x8B, 0xEC, 0x51, 0x53 };  // push ebp; mov ebp,esp; push ecx; push ebx
static u8 connect_trampoline[10];
static u8 *connect_entry;
static void *connect_previous;  // what the jump at the entry went to before us (netcore's hook), or NULL
static const PLUGIN_INFO *plugin;

typedef BOOLEAN(NTAPI *ConnectInterrupt)(PKINTERRUPT);

static BOOLEAN NTAPI hooked_connect(PKINTERRUPT interrupt)
{
    if (interrupt->BusInterruptLevel == USB0_IRQ) {
        vohci_title_interrupt = interrupt;
        note("title's USB interrupt recorded (IRQL %u)", (ULONG)interrupt->Irql);
        return TRUE;
    }
    if (connect_previous) return ((ConnectInterrupt)connect_previous)(interrupt);
    return ((ConnectInterrupt)(void *)connect_trampoline)(interrupt);
}

static void put_jump(u8 *out, const void *at, const void *target)
{
    u32 displacement = (u32)target - ((u32)at + 5);
    out[0] = 0xE9;
    for (int i = 0; i < 4; i++) out[1 + i] = (u8)(displacement >> (8 * i));
}

static bool hook_connect_interrupt(void)
{
    u8 *entry = plugin->kexport(KE_CONNECT_INTERRUPT);
    if (!entry) return false;
    if (entry[0] == 0xE9) {
        if (netcore_find()) {
            // netcore's hook (it loads first): go before it
            connect_previous = plugin->patch_branch(entry, (void *)hooked_connect);
            connect_entry = entry;
            return true;
        }
        // left from an earlier title (quick reboots keep kernel code, not plugin memory)
        plugin->patch_bytes(entry, connect_prologue, sizeof connect_prologue);
    }
    for (ULONG i = 0; i < sizeof connect_prologue; i++)
        if (entry[i] != connect_prologue[i]) return false;
    for (ULONG i = 0; i < sizeof connect_prologue; i++) connect_trampoline[i] = connect_prologue[i];
    put_jump(connect_trampoline + 5, connect_trampoline + 5, entry + 5);
    u8 jump[5];
    put_jump(jump, entry, (void *)hooked_connect);
    plugin->patch_bytes(entry, jump, sizeof jump);
    connect_entry = entry;
    return true;
}

static void unhook_connect_interrupt(void)
{
    u8 *entry = connect_entry;
    if (!entry || entry[0] != 0xE9) return;
    u32 target = (u32)entry + 5 + (entry[1] | entry[2] << 8 | entry[3] << 16 | (u32)entry[4] << 24);
    if (target != (u32)hooked_connect) return;  // someone else's now
    if (connect_previous) plugin->patch_branch(entry, connect_previous);
    else plugin->patch_bytes(entry, connect_prologue, sizeof connect_prologue);
    connect_entry = NULL;
}

// --- start and stop -----------------------------------------------------------

static void *old_page_fault;
MMIO_PAGE_FAULT_STUB(page_fault, USB0, vohci_fault, old_page_fault)

static HAL_SHUTDOWN_REGISTRATION shutdown;

static VOID NTAPI on_shutdown(PHAL_SHUTDOWN_REGISTRATION registration)
{
    (void)registration;
    KeCancelTimer(&timer);
    host_stop();
    unhook_connect_interrupt();
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    plugin = info;
    int result = mmio_table();
    if (result) {
        note("register page not split (%u): titles keep the real controller", (ULONG)result);
        return STATUS_UNSUCCESSFUL;
    }
    if (!hook_connect_interrupt()) {
        note("KeConnectInterrupt is not the known build: titles keep the real controller");
        return STATUS_UNSUCCESSFUL;
    }
    u32 saved = mmio_interrupts_off();
    if (mmio_hook_page_fault(page_fault, &old_page_fault)) {
        mmio_interrupts_restore(saved);
        unhook_connect_interrupt();
        note("IDT is not the known layout");
        return STATUS_UNSUCCESSFUL;
    }
    mmio_trap_page(USB0, USB0_ALIAS);
    mmio_interrupts_restore(saved);

    if (ini_flag("USBPAD_POLL1MS")) {
        vohci_fast_poll();
        note("USBPAD_POLL1MS: pads polled every 1 ms");
    }
    pads_settings();
    log_counts = ini_flag("USBPAD_LOG");

    result = host_start();
    if (result) note("controller did not start (%u)", (ULONG)result);
    btpad_start();

    KeInitializeDpc(&timer_dpc, tick, NULL);
    KeInitializeTimerEx(&timer, NotificationTimer);
    LARGE_INTEGER due = { .QuadPart = -10000 };
    KeSetTimerEx(&timer, due, 1, &timer_dpc);

    HANDLE thread;
    if (NT_SUCCESS(PsCreateSystemThread(&thread, NULL, host_thread, NULL, FALSE))) NtClose(thread);

    publish();
    if (!titlehook_install(info, tab_title_loaded)) note("unknown Cerbios build: no CONTROLLERS tab");
    shutdown.NotificationRoutine = on_shutdown;
    HalRegisterShutdownNotification(&shutdown, TRUE);
    note("at %x", (ULONG)info->base);
    return STATUS_SUCCESS;
}
