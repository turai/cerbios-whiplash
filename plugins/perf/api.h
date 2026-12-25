#pragma once
/* What perf.dll offers: \Device\Perf, whose extension points at a PERF
 * table. Find it with perf_find() at passive level (a titlehook callback:
 * every plugin is loaded by then); NULL if perf is not loaded or is another
 * version.
 *
 * How it measures (the way the XDK's xbdm counters did, dmcount.c):
 *   CPU      the idle thread's KernelTime against elapsed time. The clock
 *            interrupt adds a 1 ms tick to the thread it interrupts, so
 *            the figure is a 1 ms sample, exact over a second.
 *   DPC/ISR  the PRCB's DpcTime and InterruptTime ticks: parts of CPU.
 *   GPU      NV_PGRAPH_STATUS read every millisecond: bit 0 (any part of
 *            PGRAPH busy), bit 3 (the 3D front end), bit 27 (the combiner,
 *            the back end), as xbdm's "% GPU" counters.
 *   frames   a change of PCRTC_START (the address scanned out) or of
 *            NV_PGRAPH_SURFACE (D3D's present counters) is a frame,
 *            timestamped with the performance counter in the same 1 ms
 *            timer, so frame times are good to about 1 ms.
 *
 *   network  netcore.dll's byte counters (netiso, the title, everything).
 *
 * A window is one second. The overlay pauses the title: nothing is counted
 * while it is open, so readers wanting the title's figures then take the last
 * window that ended before the pause. When it closes, the kept windows go and
 * a new second starts. */

#define PERF_DEVICE "\\Device\\Perf"
#define PERF_VERSION 2
#define PERF_WINDOWS 8    // the last windows kept
#define PERF_FRAMES 128   // the last frame times kept

typedef struct PERF_WINDOW {
    unsigned long end_ms;     // KeQueryInterruptTime in ms at its end; 0 = none yet
    unsigned short cpu, dpc, isr;           // percent x 10
    unsigned short gpu, gpu_front, gpu_back;  // percent x 10
    unsigned short fps_x10;   // flips in the window x 10 / its length
    unsigned short frame_avg_x10, frame_max_x10;  // ms x 10 of the frames that ended in it; 0 = none
    unsigned short ram_used_mb, ram_total_mb;
    // Bytes a second on the wire, from netcore.dll's counters: all of it, and
    // the title's own part. network: netcore is there and the NIC is up.
    bool network;
    unsigned long net_down, net_up, title_down, title_up;
} PERF_WINDOW;

typedef struct PERF {
    unsigned long version;  // PERF_VERSION
    // The newest window that ended at or before ms (0: the newest); false if none.
    bool (*window)(unsigned long ms, PERF_WINDOW *out);
    // Frame times in ms x 10, oldest first, of frames that ended at or
    // before ms (0: now); returns how many (at most max, PERF_FRAMES).
    unsigned long (*frames)(unsigned long ms, unsigned short *out, unsigned long max);
} PERF;

static inline const PERF *perf_find(void)
{
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, PERF_DEVICE);
    if (!NT_SUCCESS(ObReferenceObjectByName(&name, 0, IoDeviceObjectType, NULL, (PVOID *)&device))) return NULL;
    const PERF *table = device->DeviceExtension ? *(const PERF **)device->DeviceExtension : NULL;
    ObfDereferenceObject(device);
    return table && table->version == PERF_VERSION ? table : NULL;
}
