#pragma once
/* netcore: the shared network layer for plugins (netcore.dll).
 *
 * netcore owns the console's NIC: the MCPX driver, the virtual NIC that the
 * title's own network stack runs on (vnic.c), the NIC interrupt and the
 * KeConnectInterrupt hook. Network plugins (netiso, netstats, ...) use it
 * through the table below (most easily via client.h) instead of driving the chip themselves, so any
 * number of them can share the one NIC.
 *
 * Finding it: netcore creates \Device\NetCore with a pointer to its table in
 * the device extension; netcore_find() looks it up. Plugins load in file name
 * order, so netcore.dll must sort before its users (it does before netiso.dll
 * and netstats.dll). A client that does not find it should unload. */
#include <xboxkrnl/xboxkrnl.h>
#include "ip.h"

#ifndef NETCORE_TYPES
#define NETCORE_TYPES
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#endif

#define NETCORE_DEVICE "\\Device\\NetCore"
#define NETCORE_VERSION 4   // 3: share, 4: listen and udp_send_from. Fields are only ever added at the end of the table
#define NETCORE_OLDEST 2    // the oldest netcore.dll a plugin still works with: check version before a later field

#ifndef XNET_ETHERNET_LINK_ACTIVE
#define XNET_ETHERNET_LINK_ACTIVE      0x01
#define XNET_ETHERNET_LINK_100MBPS     0x02
#define XNET_ETHERNET_LINK_10MBPS      0x04
#define XNET_ETHERNET_LINK_FULL_DUPLEX 0x08
#define XNET_ETHERNET_LINK_HALF_DUPLEX 0x10
#endif

/* The real NIC's counters, since this boot. Read-only for clients. */
typedef struct NIC_STATS {
    u32 reclaims;                 // times the NIC was taken back from a title that reset it
    u32 frame_waits, frame_timeouts;  // interrupt waits in wait_for_frames, and those that ran out
    u64 waited_us;                // time spent in those waits
    u32 rx_restarts;              // receiver restarts after it ran out of buffers
    u32 register_reads;           // NIC register reads
    u32 tx_failures;              // frames not sent: the transmit ring stayed full
    u32 rx_dropped, rx_drop_flags;  // receive descriptors thrown away, and their flag bits ORed
    u32 rx_missed;                // frames the NIC lost (its missed-frame flag)
    u32 tx_sent;                  // frames handed to the NIC; a frame's sequence is tx_sent before its send
    u32 tx_stalls;                // frame waits that found a sent frame stuck in the ring (kicked again)
    u32 tx_status, tx_errors, tx_retried;  // sent frames: status bits ORed, with error, retried
    u64 tx_bytes, rx_bytes;       // all frames on the wire: sent (the title's too), received and taken off the ring
    int vnic_result;              // virtual NIC: 0 installed, -1 not tried, else why not
    int interrupt_hooked;         // KeConnectInterrupt hooked (0: unknown kernel build, titles keep their interrupt)
    u32 rx_resyncs;               // times the NIC was found one descriptor behind the reader (nic_mcpx.c, step_back)
} NIC_STATS;

/* The title's virtual NIC. */
typedef struct VNIC_STATS {
    u32 emulated, passed, unknown;  // register accesses: title (modelled), kernel (to the chip), not decoded
    u32 tx_frames, tx_dropped, rx_frames, rx_dropped, rx_no_buffer, interrupts, resets;
    u32 rx_gap_max_ms, tx_gap_max_ms, rx_gaps_1s, tx_gaps_1s;  // longest pause between the title's frames, and pauses over 1 s
    u32 rx_by_reader, rx_delay_max_us;  // frames for the title found by a ring reader; longest since the real interrupt
    u32 rx_delay_10ms;                  // frames that reached the title over 10 ms after it
    u64 tx_bytes, rx_bytes;             // the title's own traffic: frames sent, frames handed to it
} VNIC_STATS;

typedef struct NETCORE {
    u32 version;  // NETCORE_VERSION
    /* Brings the NIC up (once; later calls take it back if a title reset it).
     * PASSIVE level the first time: it waits for the link. 0 = up. */
    int (*init)(void);
    int (*up)(void);       // nonzero while the NIC is running
    u32 (*link)(void);     // XNET_ETHERNET_LINK_* found by init
    void (*mac)(u8 mac[6]);
    /* Queues a whole Ethernet frame (header included, up to 1514 bytes) on the
     * shared transmit ring. Any IRQL. 0 = queued. */
    int (*send)(const void *frame, u32 length);
    /* Datagrams to this UDP port are left in the ring for udp_recv (one
     * claimant: netiso), and udp_send sends from it. Every other frame goes to
     * the title. */
    void (*claim_udp)(u16 port);
    /* The console's IPv4 address, once it has one: fixed (plugins.ini), from
     * DHCP or the title's DHCP, or link-local. 0 = there is one. NIC up
     * first; the first call waits for DHCP, a few seconds at most. */
    int (*ip_up)(void);
    const IP_CONFIG *ip;
    void (*ip_service)(void);  // PASSIVE, now and then from a thread: renews the lease, saves a new address
    int (*resolve)(NET_PEER *peer);  // fills in peer->mac from peer->ip (all 255: broadcast). 0 = found
    int (*udp_send)(const NET_PEER *to, const void *data, u32 length);  // 0 = queued; one frame, UDP_DATA_MAX bytes
    /* The next datagram's data, its length, or 0. data is best 2 bytes past a
     * dword boundary, as the data in the ring is. */
    int (*udp_recv)(NET_PEER *from, void *data, u32 capacity);
    void (*reading)(int busy);  // the claimant waits for datagrams: keep them rather than drop them
    void (*wait_for_frames)(void);  // sleeps until frames arrive (on the NIC interrupt), or ~2 ms
    void (*restart_if_starved)(void);  // a receiver out of buffers is restarted
    int (*frame_pending)(u32 sequence);  // the NIC has not sent frame `sequence` (NIC_STATS.tx_sent before its send) yet
    u32 (*now_us)(void);  // microseconds, from the performance counter
    void (*write_trace)(void);  // does nothing any more (it wrote the title's frame timeline); kept for its place
    const NIC_STATS *nic;
    const VNIC_STATS *vnic;
    /* Version 3. For a title that starts without a link while the NIC is still
     * wanted (init, once there is one): its network stack gets the virtual NIC
     * right away and hears of the link when init brings the NIC up. Without
     * this it starts on the real NIC, which init then takes from it for good.
     * PASSIVE, before the title's first instruction. */
    void (*share)(void);
    /* Version 4. A second UDP port, next to the claimed one, for a few small
     * datagrams (one listener: xdi). heard is called with interrupts off, from a
     * DPC or whichever thread looks through the ring: copy what is needed and
     * return. Without a title on the network nobody looks: ip_service does.
     * from->mac is filled in, so an answer needs no resolve. NULL: no more. */
    void (*listen)(u16 port, UDP_HEARD heard);
    int (*udp_send_from)(u16 port, const NET_PEER *to, const void *data, u32 length);  // udp_send, from this port
} NETCORE;

/* The running netcore, or NULL (not loaded, or older). PASSIVE level. */
static inline const NETCORE *netcore_find(void)
{
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, NETCORE_DEVICE);
    if (!NT_SUCCESS(ObReferenceObjectByName(&name, 0, IoDeviceObjectType, NULL, (PVOID *)&device))) return NULL;
    const NETCORE *core = device->DeviceExtension ? *(const NETCORE **)device->DeviceExtension : NULL;
    ObfDereferenceObject(device);
    return core && core->version >= NETCORE_OLDEST ? core : NULL;
}
