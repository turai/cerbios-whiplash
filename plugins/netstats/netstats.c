// netstats.dll: broadcasts the console's stats once a second as a raw
// Ethernet frame (EtherType 0x88B5), for a PC or a display on the LAN
// (apps/netstats/listen.pl prints them). Same kind of numbers as Cerbios'
// in-game LCD, plus the network rate. Sends through netcore.dll, so it shares
// the NIC with netiso and the title.
//
// The NIC comes up when this plugin loads, before the title's code runs, so
// every title's own networking runs on netcore's virtual NIC.
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#define NETCORE_CLIENT_IMPLEMENTATION
#include "../netcore/client.h"

#define ETHERTYPE_STATS 0x88B5  // IEEE 802 local experimental
#define INTERVAL_MS 1000
#define POLL_MS 100  // FPS: Cerbios publishes once a second and its in-app LCD clears it
#define FPS_HOLD_MS 2000  // a count not seen again for this long is over (the title stopped drawing)
#define SMC_ADDRESS 0x20
#define SMC_CPU_TEMP 0x09
#define SMC_BOARD_TEMP 0x0A
#define SMC_FAN_SPEED 0x10  // 0..50, as set: percent / 2

// The frame after the Ethernet header. Little-endian, packed; version 1.
// A field the plugin does not know yet is 0. Later versions only append.
typedef struct __attribute__((packed)) {
    char magic[4];       // "CRBS" (Cerbios stats)
    u8 version, size;    // 1, sizeof this struct
    u16 interval_ms;     // between frames
    u32 sequence;        // since this plugin loaded (each title start)
    u32 title_id;        // the running XBE's (Cerbios' record), 0 before it loads
    u32 uptime_ms;       // since the kernel started this title
    u8 cpu_temp_c, board_temp_c, fan_percent, reserved;
    u16 fps_x10;         // frames per second x 10 (Cerbios counts whole frames); 0 = not known
    u16 cpu_mhz;
    u32 memory_total_kb, memory_free_kb;
    u32 tx_bytes_s, rx_bytes_s;              // the whole NIC, over the last interval
    u32 title_tx_bytes_s, title_rx_bytes_s;  // of that, the title's own traffic
    u64 tx_bytes, rx_bytes;                  // totals since the NIC came up
} STATS_FRAME;

static struct __attribute__((packed)) {
    u8 destination[6], source[6];
    u8 type[2];
    STATS_FRAME stats;  // over the 60-byte minimum: no padding
} frame;

// Cerbios' frame count of the last full second (CerbiosFps), polled every
// POLL_MS. With its in-app LCD on, the LCD thread reads and clears it: only
// looked at, a nonzero value caught between the two is the count. Without the
// LCD nobody else reads it, so it is taken (cleared), and a title that stops
// drawing shows 0 rather than its last count. Neither LCD nor screenshots on:
// Cerbios has no D3D hook, and it stays 0.
static u32 fps, fps_seen_ms;

// Cerbios' values sit in kernel memory that the dashboard may free (its
// version string there already is gone in UIX): read them only while present.
static bool cerbios_readable(void)
{
    return cerbios_supported() && MmIsAddressValid((void *)&CerbiosFps) && MmIsAddressValid((void *)CerbiosConfig) &&
           MmIsAddressValid((void *)&CerbiosTitleId) && MmIsAddressValid((void *)&CerbiosCpuHz);
}

static void poll_fps(u32 now_ms)
{
    if (!cerbios_readable()) return;
    u32 count;
    if (CerbiosConfig->inapp_lcd) {
        count = CerbiosFps;
    } else {
        count = 0;
        __asm__ volatile("xchgl %0, %1" : "+r"(count), "+m"(CerbiosFps) :: "memory");
    }
    if (count) fps = count, fps_seen_ms = now_ms;
    else if ((LONG)(now_ms - fps_seen_ms) > FPS_HOLD_MS) fps = 0;  // signed: the overlay sets KeTickCount back
}

static u8 smc_read(u8 command)
{
    ULONG value = 0;
    return NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, command, FALSE, &value)) ? (u8)value : 0;
}

// 64 by 32 bit division (no CRT helper in a plugin); the quotient must fit 32 bits.
static u32 divide64(u64 value, u32 divisor)
{
    u32 high = (u32)(value >> 32) % divisor, low = (u32)value, quotient, remainder;
    __asm__("divl %4" : "=a"(quotient), "=d"(remainder) : "a"(low), "d"(high), "rm"(divisor));
    return quotient;
}

static u32 per_second(u64 now, u64 before, u32 elapsed_ms)
{
    u32 bytes = (u32)(now - before);  // one interval: far below 4 GB
    return elapsed_ms ? divide64((u64)bytes * 1000, elapsed_ms) : 0;
}

static void fill(STATS_FRAME *s, u32 elapsed_ms)
{
    static u64 last_tx, last_rx, last_title_tx, last_title_rx;
    u64 tx = nic_stats.tx_bytes, rx = nic_stats.rx_bytes, title_tx = vnic.tx_bytes, title_rx = vnic.rx_bytes;

    s->sequence++;
    s->title_id = cerbios_readable() ? CerbiosTitleId : 0;
    s->uptime_ms = (u32)(KeQueryInterruptTime() / 10000);  // KeTickCount skips the overlay's pauses
    s->cpu_temp_c = smc_read(SMC_CPU_TEMP);
    s->board_temp_c = smc_read(SMC_BOARD_TEMP);
    s->fan_percent = smc_read(SMC_FAN_SPEED) * 2;
    s->cpu_mhz = cerbios_readable() ? (u16)(CerbiosCpuHz / 1000000) : 0;
    s->fps_x10 = (u16)(fps * 10);

    MM_STATISTICS memory = { .Length = sizeof memory };
    if (NT_SUCCESS(MmQueryStatistics(&memory))) {
        s->memory_total_kb = memory.TotalPhysicalPages * 4;
        s->memory_free_kb = memory.AvailablePages * 4;
    }

    s->tx_bytes_s = per_second(tx, last_tx, elapsed_ms);
    s->rx_bytes_s = per_second(rx, last_rx, elapsed_ms);
    s->title_tx_bytes_s = per_second(title_tx, last_title_tx, elapsed_ms);
    s->title_rx_bytes_s = per_second(title_rx, last_title_rx, elapsed_ms);
    s->tx_bytes = tx;
    s->rx_bytes = rx;
    last_tx = tx, last_rx = rx, last_title_tx = title_tx, last_title_rx = title_rx;
}

static VOID NTAPI sender(PVOID context)
{
    (void)context;
    u32 last = KeTickCount;
    for (;;) {
        LARGE_INTEGER poll = { .QuadPart = -10000LL * POLL_MS };
        KeDelayExecutionThread(KernelMode, FALSE, &poll);
        u32 now = KeTickCount;
        poll_fps(now);
        if ((LONG)(now - last) < 0) last = now;  // KeTickCount set back (the overlay's pause)
        if (now - last < INTERVAL_MS) continue;
        // Not init: that may reprogram the rings, and netiso's reader takes no
        // lock against this thread. Without a link at load, frames start once
        // netiso brings the NIC up.
        if (!nic_up()) continue;
        nic_mac(frame.source);
        fill(&frame.stats, now - last);
        last = now;
        nic_send(&frame, sizeof frame);
    }
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    // Now, while its version string is there: the build is looked up once and
    // kept, and the dashboard frees that memory (reading it from the thread
    // later faulted, bugcheck 0x1E at 0x8006B710).
    cerbios_supported();
    if (netcore_attach()) {
        DbgPrint("netstats: netcore.dll is not loaded (it must sort before netstats.dll)\n");
        return STATUS_UNSUCCESSFUL;
    }
    // Here rather than in the thread: the virtual NIC must be in place before
    // the title's network stack touches the chip.
    if (nic_init()) DbgPrint("netstats: NIC not up (no link?); sending once another plugin brings it up\n");

    for (int i = 0; i < 6; i++) frame.destination[i] = 0xFF;
    frame.type[0] = ETHERTYPE_STATS >> 8;
    frame.type[1] = ETHERTYPE_STATS & 0xFF;
    STATS_FRAME *s = &frame.stats;
    s->magic[0] = 'C', s->magic[1] = 'R', s->magic[2] = 'B', s->magic[3] = 'S';
    s->version = 1;
    s->size = sizeof *s;
    s->interval_ms = INTERVAL_MS;

    HANDLE thread;
    NTSTATUS status = PsCreateSystemThread(&thread, NULL, sender, NULL, FALSE);
    if (!NT_SUCCESS(status)) return status;
    NtClose(thread);
    DbgPrint("netstats at %08x\n", (ULONG)info->base);
    return STATUS_SUCCESS;
}
