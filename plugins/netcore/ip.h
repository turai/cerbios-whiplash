#pragma once
/* The little of IPv4 that netcore needs: its address (DHCP, the title's DHCP,
 * link-local or fixed), ARP, and UDP datagrams of one frame. ip.c touches no
 * hardware and no kernel, so netiso/test/host.c runs it on a PC.
 *
 * Interrupts off around every function here: frames come in from the NIC's
 * DPC as well as from readers. */
#include "peer.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

typedef enum { IP_NONE, IP_FIXED, IP_DHCP, IP_TITLE, IP_SAVED, IP_LINK_LOCAL } IP_SOURCE;

typedef struct IP_CONFIG {
    u8 address[4], mask[4], router[4];
    u32 source;    // IP_SOURCE: where the address is from
    u32 changes;   // counts every new address, mask or router
} IP_CONFIG;

extern IP_CONFIG ip_config;

#define UDP_HEADERS 42  // Ethernet, IPv4 and UDP headers before the data
#define UDP_DATA_MAX (1514 - UDP_HEADERS)

void ip_start(const u8 mac[6], u32 seed);
void ip_set(const u8 address[4], const u8 mask[4], const u8 router[4], IP_SOURCE source);
// Asks for an address; saved (or NULL) is the one from the last boot, asked for first.
void ip_ask(const u8 saved[4]);
void ip_tick(void);  // sends what is due: DHCP questions, renewals
void ip_link_local(u8 address[4]);  // this console's 169.254.x.y

typedef void (*UDP_HEARD)(const NET_PEER *from, const void *data, u32 length);
void udp_listen(u16 port, UDP_HEARD heard);  // ip_input hands this port's datagrams to heard
void udp_claim(u16 port);
// The length of the data of a datagram for the claimed port, or -1.
int udp_claimed(const u8 *frame, u32 length);
void udp_from(const u8 *frame, NET_PEER *from);
int udp_put(const NET_PEER *to, u16 from_port, const void *data, u32 length);  // 0 = sent

// Looks at a received frame that is not claimed: answers ARP, takes DHCP
// answers. 1 = it was ours alone; 0 = the title gets it too.
int ip_input(const u8 *frame, u32 length);
void ip_title_sent(const u8 *frame, u32 length);  // a frame the title sent

// Fills in peer->mac; 0 = known. Else the question was sent: receive, and ask again.
int ip_resolve(NET_PEER *peer);
int ip_resolved(void);  // the answer to ip_resolve's question has come

// From the driver:
int nic_send_locked(const void *frame, u32 length);
u32 now_ms(void);
