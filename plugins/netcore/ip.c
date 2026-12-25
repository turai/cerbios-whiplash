#include "ip.h"

#define ETH 14
#define TYPE_IP 0x0800
#define TYPE_ARP 0x0806
#define ARP_LENGTH 42
#define PROTOCOL_UDP 17
#define FRAME_MIN 60

#define DHCP_SERVER 67
#define DHCP_CLIENT 68
#define DHCP_FIXED 240  // up to and with the magic number; options follow
#define DISCOVER 1
#define OFFER 2
#define REQUEST 3
#define ACK 5
#define NAK 6
#define RELEASE 7

#define CONFIRM_TRIES 2    // the saved address, then a new one from scratch
#define REQUEST_TRIES 3
#define FIRST_WAIT_MS 250  // doubles with each unanswered question
#define LONGEST_WAIT_MS 64000
#define LEASE_MAX_S 86400  // a longer lease is renewed as if it were this long
#define OLD_ADDRESS_MS 5000

IP_CONFIG ip_config;

static u8 my_mac[6];
static u8 frame_out[1514];
static u16 claimed_port, listen_port, packet_id;
static UDP_HEARD listener;

// CONFIRMING: asking to keep a known address (last boot's, or a lease half
// over). LOOKING: asking for any. TAKING: asking for the one just offered.
static enum { IDLE, CONFIRMING, LOOKING, TAKING, BOUND } state;
static u8 wanted[4], server[4];
static u32 exchange, tries, sent_at, renew_at;

// After a change of address: answers to requests sent from the old one still come.
static u8 old_address[4];
static u32 old_until;

static u8 arp_ip[4], arp_mac[6];
static int arp_known;

static const u8 everyone[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const u8 none[4];

static void put16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static u32 get16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static void put32(u8 *p, u32 v) { put16(p, v >> 16); put16(p + 2, v & 0xFFFF); }
static u32 get32(const u8 *p) { return get16(p) << 16 | get16(p + 2); }
static void zero(u8 *d, u32 n) { while (n--) *d++ = 0; }
static void copy(u8 *d, const u8 *s, u32 n) { while (n--) *d++ = *s++; }
static int same(const u8 *a, const u8 *b, u32 n)
{
    while (n && *a == *b) a++, b++, n--;
    return !n;
}

void ip_start(const u8 mac[6], u32 seed)
{
    copy(my_mac, mac, 6);
    exchange = seed ^ get32(mac + 2);
}

void ip_set(const u8 address[4], const u8 mask[4], const u8 router[4], IP_SOURCE source)
{
    ip_config.source = source;
    if (same(address, ip_config.address, 4) && same(mask, ip_config.mask, 4) && same(router, ip_config.router, 4)) return;
    if (!same(address, ip_config.address, 4)) {
        copy(old_address, ip_config.address, 4);
        old_until = now_ms() + OLD_ADDRESS_MS;
    }
    copy(ip_config.address, address, 4);
    copy(ip_config.mask, mask, 4);
    copy(ip_config.router, router, 4);
    ip_config.changes++;
    arp_known = 0;  // the way to a peer may be another
}

void ip_link_local(u8 address[4])
{
    address[0] = 169;
    address[1] = 254;
    address[2] = (u8)(1 + my_mac[4] % 254);  // .0 and .255 are reserved
    address[3] = my_mac[5];
}

static int is_mine(const u8 *ip)
{
    if (get32(ip) == 0) return 0;
    if (same(ip, ip_config.address, 4)) return 1;
    return same(ip, old_address, 4) && (int)(old_until - now_ms()) > 0;
}

// Sends frame_out: its UDP data (length bytes) is in place at UDP_HEADERS.
static int send_datagram(const u8 *mac, const u8 *from, const u8 *to, u32 from_port, u32 to_port, u32 length)
{
    u8 *f = frame_out, *ip = f + ETH, *udp = ip + 20;
    copy(f, mac, 6);
    copy(f + 6, my_mac, 6);
    put16(f + 12, TYPE_IP);
    zero(ip, 28);
    ip[0] = 0x45;
    put16(ip + 2, 28 + length);
    put16(ip + 4, ++packet_id);
    ip[8] = 64;
    ip[9] = PROTOCOL_UDP;
    copy(ip + 12, from, 4);
    copy(ip + 16, to, 4);
    u32 sum = 0;
    for (int i = 0; i < 20; i += 2) sum += get16(ip + i);
    sum = (sum & 0xFFFF) + (sum >> 16);
    sum += sum >> 16;
    put16(ip + 10, ~sum & 0xFFFF);
    put16(udp, from_port);
    put16(udp + 2, to_port);
    put16(udp + 4, 8 + length);
    // No UDP checksum (0): optional over IPv4, and the frame has its CRC.
    u32 total = UDP_HEADERS + length;
    if (total < FRAME_MIN) {
        zero(f + total, FRAME_MIN - total);
        total = FRAME_MIN;
    }
    return nic_send_locked(f, total);
}

int udp_put(const NET_PEER *to, u16 from_port, const void *data, u32 length)
{
    if (length > UDP_DATA_MAX) return -1;
    copy(frame_out + UDP_HEADERS, data, length);
    return send_datagram(to->mac, ip_config.address, to->ip, from_port, to->port, length);
}

void udp_claim(u16 port) { claimed_port = port; }

void udp_listen(u16 port, UDP_HEARD heard)
{
    listen_port = port;
    listener = heard;
}

// The length of a whole UDP datagram's data, or -1: IP options and fragments
// are not for us.
static int udp_length(const u8 *f, u32 length)
{
    if (length < UDP_HEADERS || get16(f + 12) != TYPE_IP) return -1;
    const u8 *ip = f + ETH;
    if (ip[0] != 0x45 || ip[9] != PROTOCOL_UDP || get16(ip + 6) & 0x3FFF) return -1;
    u32 packet = get16(ip + 2), datagram = get16(ip + 24);
    if (packet > length - ETH || packet < 28 || datagram < 8 || datagram > packet - 20) return -1;
    return (int)datagram - 8;
}

int udp_claimed(const u8 *f, u32 length)
{
    if (!claimed_port || length < UDP_HEADERS || get16(f + 36) != claimed_port) return -1;
    return udp_length(f, length);
}

void udp_from(const u8 *f, NET_PEER *from)
{
    copy(from->mac, f + 6, 6);
    copy(from->ip, f + 26, 4);
    from->port = (u16)get16(f + 34);
}

static void send_arp(u32 operation, const u8 *from, const u8 *mac, const u8 *ip)
{
    u8 *f = frame_out;
    zero(f, FRAME_MIN);
    copy(f, mac, 6);
    copy(f + 6, my_mac, 6);
    put16(f + 12, TYPE_ARP);
    put16(f + 14, 1);  // Ethernet
    put16(f + 16, TYPE_IP);
    f[18] = 6;
    f[19] = 4;
    put16(f + 20, operation);
    copy(f + 22, my_mac, 6);
    copy(f + 28, from, 4);
    if (operation == 2) copy(f + 32, mac, 6);
    copy(f + 38, ip, 4);
    nic_send_locked(f, FRAME_MIN);
}

static void arp_input(const u8 *f, u32 length)
{
    if (length < ARP_LENGTH || get16(f + 14) != 1 || get16(f + 16) != TYPE_IP) return;
    // The title's own questions, sent back by a wifi bridge: an answer would
    // tell the title that its new address is taken.
    if (same(f + 22, my_mac, 6)) return;
    if (get32(arp_ip) && same(f + 28, arp_ip, 4)) {
        copy(arp_mac, f + 22, 6);
        arp_known = 1;
    }
    if (get16(f + 20) == 1 && is_mine(f + 38)) {
        u8 mac[6], ip[4], asked[4];
        copy(mac, f + 22, 6);
        copy(ip, f + 28, 4);
        copy(asked, f + 38, 4);
        send_arp(2, asked, mac, ip);
    }
}

int ip_resolve(NET_PEER *peer)
{
    if (get32(peer->ip) == 0xFFFFFFFF) {
        copy(peer->mac, everyone, 6);
        return 0;
    }
    // Another network's go to the router; without one, ask for the peer itself.
    u32 mask = get32(ip_config.mask);
    int near = (get32(peer->ip) & mask) == (get32(ip_config.address) & mask) || !get32(ip_config.router);
    const u8 *hop = near ? peer->ip : ip_config.router;
    if (!same(hop, arp_ip, 4)) {
        copy(arp_ip, hop, 4);
        arp_known = 0;
    }
    if (!arp_known) {
        send_arp(1, ip_config.address, everyone, hop);
        return -1;
    }
    copy(peer->mac, arp_mac, 6);
    return 0;
}

static u8 *option(u8 *at, u8 code, const u8 *data, u8 length)
{
    *at++ = code;
    *at++ = length;
    copy(at, data, length);
    return at + length;
}

static void send_dhcp(u8 type)
{
    static const u8 magic[4] = { 0x63, 0x82, 0x53, 0x63 }, asked_for[3] = { 1, 3, 51 };  // mask, router, lease
    u8 *d = frame_out + UDP_HEADERS, *at = d + DHCP_FIXED;
    zero(d, 300);
    d[0] = d[1] = 1;  // a question, Ethernet
    d[2] = 6;
    put32(d + 4, exchange);
    d[10] = 0x80;  // answer by broadcast: we may not have the address yet
    copy(d + 28, my_mac, 6);
    copy(d + 236, magic, 4);
    // No client id: a server then goes by the MAC, the same as the title's.
    at = option(at, 53, &type, 1);
    if (get32(wanted)) at = option(at, 50, wanted, 4);
    if (state == TAKING) at = option(at, 54, server, 4);
    at = option(at, 55, asked_for, sizeof asked_for);
    *at = 255;
    static const u8 broadcast[4] = { 255, 255, 255, 255 };
    send_datagram(everyone, none, broadcast, DHCP_CLIENT, DHCP_SERVER, 300);  // 300: BOOTP's shortest
    sent_at = now_ms();
    tries++;
}

static void ask(int next)
{
    state = next;
    tries = 0;
    exchange++;
    if (next == LOOKING) zero(wanted, 4);
    send_dhcp(next == LOOKING ? DISCOVER : REQUEST);
}

void ip_ask(const u8 saved[4])
{
    if (state != IDLE || ip_config.source == IP_FIXED) return;
    if (saved && get32(saved)) {
        copy(wanted, saved, 4);
        ask(CONFIRMING);
    } else {
        ask(LOOKING);
    }
}

void ip_tick(void)
{
    if (ip_config.source == IP_FIXED || state == IDLE) return;
    u32 now = now_ms();
    if (state == BOUND) {
        if ((int)(now - renew_at) < 0) return;
        copy(wanted, ip_config.address, 4);
        ask(CONFIRMING);
        return;
    }
    u32 wait = FIRST_WAIT_MS;
    for (u32 i = 1; i < tries && wait < LONGEST_WAIT_MS; i++) wait *= 2;
    if (now - sent_at < wait) return;
    // The address in use is kept whatever happens: only a new one replaces it.
    if ((state == CONFIRMING && tries >= CONFIRM_TRIES) || (state == TAKING && tries >= REQUEST_TRIES)) ask(LOOKING);
    else send_dhcp(state == LOOKING ? DISCOVER : REQUEST);
}

typedef struct {
    u8 type;
    u8 mask[4], router[4], server[4];
    u32 lease;
} DhcpOptions;

static DhcpOptions read_options(const u8 *at, const u8 *end)
{
    DhcpOptions o = { .mask = { 255, 255, 255, 0 }, .lease = 3600 };
    while (at < end && *at != 255) {
        if (!*at) {
            at++;
            continue;
        }
        if (end - at < 2 || end - at < 2 + at[1]) break;
        const u8 *data = at + 2;
        u8 length = at[1];
        if (at[0] == 53 && length >= 1) o.type = data[0];
        else if (length >= 4) {
            if (at[0] == 1) copy(o.mask, data, 4);
            else if (at[0] == 3) copy(o.router, data, 4);
            else if (at[0] == 51) o.lease = get32(data);
            else if (at[0] == 54) copy(o.server, data, 4);
        }
        at += 2 + length;
    }
    return o;
}

static void bind(const u8 *address, const DhcpOptions *o, IP_SOURCE source)
{
    ip_set(address, o->mask, o->router, source);
    u32 lease = o->lease > LEASE_MAX_S ? LEASE_MAX_S : o->lease < 60 ? 60 : o->lease;
    renew_at = now_ms() + lease * 500;
    state = BOUND;
}

// A DHCP answer to this console, ours or the title's (told apart by the
// exchange number). The title's counts too: with the same MAC a server gives
// both the same address, and should it not, the title's is the one to use.
static int dhcp_input(const u8 *d, u32 length)
{
    if (length < DHCP_FIXED || d[0] != 2 || get32(d + 236) != 0x63825363 || !same(d + 28, my_mac, 6)) return 0;
    DhcpOptions o = read_options(d + DHCP_FIXED, d + length);
    const u8 *address = d + 16;
    int asking = state == CONFIRMING || state == LOOKING || state == TAKING;
    int ours = asking && get32(d + 4) == exchange;
    if (!ours) {
        // Address 0: an answer to a title that only asked for settings.
        if (o.type == ACK && get32(address) && ip_config.source != IP_FIXED) bind(address, &o, IP_TITLE);
        return 0;
    }
    if (o.type == OFFER && state == LOOKING && get32(address)) {
        copy(wanted, address, 4);
        copy(server, o.server, 4);
        state = TAKING;
        tries = 0;
        send_dhcp(REQUEST);
    } else if (o.type == ACK && state != LOOKING && get32(address)) {
        bind(address, &o, IP_DHCP);
    } else if (o.type == NAK && state != LOOKING) {
        ask(LOOKING);
    }
    return 1;
}

int ip_input(const u8 *f, u32 length)
{
    if (length < ETH) return 0;
    if (get16(f + 12) == TYPE_ARP) {
        arp_input(f, length);
        return 0;
    }
    int data = udp_length(f, length);
    if (data >= 0 && listener && get16(f + 36) == listen_port) {
        NET_PEER from;
        udp_from(f, &from);
        listener(&from, f + UDP_HEADERS, (u32)data);
        return 1;
    }
    if (data < 0 || get16(f + 34) != DHCP_SERVER || get16(f + 36) != DHCP_CLIENT) return 0;
    return dhcp_input(f + UDP_HEADERS, (u32)data);
}

// A title that gives its address back gives back ours: ask for it again.
void ip_title_sent(const u8 *f, u32 length)
{
    int data = udp_length(f, length);
    if (data < DHCP_FIXED || get16(f + 36) != DHCP_SERVER || state != BOUND) return;
    const u8 *d = f + UDP_HEADERS;
    if (read_options(d + DHCP_FIXED, d + data).type == RELEASE && same(d + 12, ip_config.address, 4)) renew_at = now_ms() + 1000;
}

int ip_resolved(void) { return arp_known; }
