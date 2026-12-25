#pragma once
/* netcore client library, for plugins that use netcore.dll (netcore.h).
 *
 * Header-only: every file of the plugin includes it, and exactly one also
 * defines NETCORE_CLIENT_IMPLEMENTATION before including it, which emits the
 * functions:
 *
 *     #define NETCORE_CLIENT_IMPLEMENTATION
 *     #include "../netcore/client.h"
 *
 * Call netcore_attach() in PluginEntry before anything else here, and unload
 * (return a failure) if it fails. The nic_* functions forward to netcore's
 * table; their meaning is documented there. */
#include "netcore.h"

extern const NETCORE *netcore;  // set by netcore_attach

int netcore_attach(void);  // finds netcore.dll; 0 = found. PASSIVE level.

int nic_init(void);
int nic_up(void);
u32 nic_link(void);
void nic_mac(u8 mac[6]);
int nic_send(const void *frame, u32 length);
void nic_claim_udp(u16 port);
int ip_up(void);
int udp_send(const NET_PEER *to, const void *data, u32 length);
int udp_recv(NET_PEER *from, void *data, u32 capacity);
void nic_reading(int busy);
void wait_for_frames(void);
void nic_restart_if_starved(void);
int nic_frame_pending(u32 sequence);
u32 nic_tx_sequence(void);  // frames handed to the NIC so far: the next frame sent has this sequence
u32 now_us(void);
void stall_us(u32 microseconds);

// The counters (netcore.h), read-only.
#define nic_stats (*netcore->nic)
#define vnic (*netcore->vnic)

#ifdef NETCORE_CLIENT_IMPLEMENTATION
const NETCORE *netcore;

int netcore_attach(void)
{
    netcore = netcore_find();
    return netcore ? 0 : -1;
}

int nic_init(void) { return netcore->init(); }
int nic_up(void) { return netcore->up(); }
u32 nic_link(void) { return netcore->link(); }
void nic_mac(u8 mac[6]) { netcore->mac(mac); }
int nic_send(const void *frame, u32 length) { return netcore->send(frame, length); }
void nic_claim_udp(u16 port) { netcore->claim_udp(port); }
int ip_up(void) { return netcore->ip_up(); }
int udp_send(const NET_PEER *to, const void *data, u32 length) { return netcore->udp_send(to, data, length); }
int udp_recv(NET_PEER *from, void *data, u32 capacity) { return netcore->udp_recv(from, data, capacity); }
void nic_reading(int busy) { netcore->reading(busy); }
void wait_for_frames(void) { netcore->wait_for_frames(); }
void nic_restart_if_starved(void) { netcore->restart_if_starved(); }
int nic_frame_pending(u32 sequence) { return netcore->frame_pending(sequence); }
u32 nic_tx_sequence(void) { return netcore->nic->tx_sent; }
u32 now_us(void) { return netcore->now_us(); }
void stall_us(u32 microseconds) { KeStallExecutionProcessor(microseconds); }
#endif
