/* torture: opens and closes the overlay over and over, for faults that only
 * show once in many openings (the GPU refusing its drawing, 2026-12-23). Not
 * built with the plugins: build.sh here. Copy torture.dll to the plugins and
 * E:\Cerbios\torture.txt with the number of openings: the next title start uses
 * the file up and runs them, on a controller port with nothing in it (Guide,
 * then B). Leave the pads alone meanwhile. Progress in E:\Cerbios\torture.log,
 * what went wrong in gpu.log and overlay.log. Take torture.dll off afterwards. */
#include <xboxkrnl/xboxkrnl.h>
#include "../../plugin.h"
#include "../../ini.h"
#include "../../usbpad/api.h"
#include "../api.h"

#define FOLDER "\\Device\\Harddisk0\\Partition1\\Cerbios\\"
#define START_MS 12000   // the title gets going first
#define STUCK_MS 15000   // an opening or a closing that takes longer is the end

static void sleep_ms(ULONG ms)
{
    LARGE_INTEGER t = { .QuadPart = -10000LL * ms };
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static HANDLE open(const char *path, ULONG access, ULONG disposition, ULONG options)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return NT_SUCCESS(NtCreateFile(&file, access | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                                   disposition, options | FILE_SYNCHRONOUS_IO_NONALERT)) ? file : NULL;
}

static void log_line(const char *what, ULONG number)
{
    char line[80];
    ULONG n = 0, digits = 1;
    while (*what) line[n++] = *what++;
    while (number / digits >= 10) digits *= 10;
    for (; digits; digits /= 10) line[n++] = (char)('0' + number / digits % 10);
    for (const char *s = ", tick "; *s;) line[n++] = *s++;
    ULONG tick = KeTickCount;
    for (int shift = 28; shift >= 0; shift -= 4) line[n++] = "0123456789abcdef"[tick >> shift & 15];
    line[n++] = '\n';
    HANDLE file = open(FOLDER "torture.log", FILE_APPEND_DATA, 3, 0);
    if (!file) return;
    IO_STATUS_BLOCK io;
    LARGE_INTEGER end = { .QuadPart = -1 };
    NtWriteFile(file, NULL, NULL, NULL, &io, line, n, &end);
    NtFlushBuffersFile(file, &io);
    NtClose(file);
}

static const OVERLAY *overlay;
static USBPAD_PAD *pad;

// Until the overlay is open (or closed): false when it takes too long.
static bool wait_open(bool open)
{
    for (ULONG ms = 0; ms < STUCK_MS; ms += 10) {
        if (!!overlay->paused_ms() == open) return true;
        sleep_ms(10);
    }
    return false;
}

static VOID NTAPI run(PVOID context)
{
    (void)context;
    sleep_ms(START_MS);
    ULONG count = 0;
    char text[16] = { 0 };
    IO_STATUS_BLOCK io;
    LARGE_INTEGER at = { .QuadPart = 0 };
    HANDLE file = open(FOLDER "torture.txt", GENERIC_READ | DELETE, 1 /* FILE_OPEN */, 0x1000 /* FILE_DELETE_ON_CLOSE */);
    if (file) {
        NtReadFile(file, NULL, NULL, NULL, &io, text, sizeof text - 1, &at);
        NtClose(file);
    }
    const USBPAD *usb = usbpad_find();
    overlay = overlay_find();
    if (!ini_number(text, &count) || !count || !usb || !overlay) PsTerminateSystemThread(0);
    for (int i = 0; i < USBPAD_PLAYERS && !pad; i++)
        if (!usb->pads[i].present) pad = (USBPAD_PAD *)&usb->pads[i];
    if (!pad) {
        log_line("no free port, pads: ", USBPAD_PLAYERS);
        PsTerminateSystemThread(0);
    }
    for (int i = 0; i < 20; i++) pad->report[i] = i == 1 ? 20 : 0;
    log_line("openings to do: ", count);
    pad->present = true;
    ULONG done = 0, random = KeTickCount | 1;
    for (; done < count; done++) {
        pad->guide = true;
        sleep_ms(60);
        bool ok = wait_open(true);
        pad->guide = false;
        if (!ok) break;
        random = random * 1103515245u + 12345u;
        sleep_ms(450 + (random >> 16) % 100);  // B must go down once the menu runs (up to 264 ms seen): held before, it does not count
        pad->report[PAD_B] = 255;
        sleep_ms(120);
        pad->report[PAD_B] = 0;
        if (!wait_open(false)) break;
        random = random * 1103515245u + 12345u;
        sleep_ms(250 + (random >> 16) % 250);  // let go long enough to open again, at any point of a frame
        if ((done + 1) % 25 == 0) log_line("openings: ", done + 1);
    }
    pad->guide = false;
    pad->present = false;
    log_line(done == count ? "done, openings: " : "STUCK after openings: ", done);
    PsTerminateSystemThread(0);
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    HANDLE thread;
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    if (!NT_SUCCESS(PsCreateSystemThread(&thread, NULL, run, NULL, FALSE))) return STATUS_UNSUCCESSFUL;
    NtClose(thread);
    return STATUS_SUCCESS;
}
