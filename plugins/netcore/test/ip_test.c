/* Unit test of ip.c with a made-up clock and server.
 * Build and run: gcc -g -fsanitize=address,undefined -o ip_test ip_test.c ../ip.c && ./ip_test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ip.h"

static u32 clock_ms = 0xFFFFF000u;  // wraps during the test
static u8 last[1514], mac[6] = { 0, 0x50, 0xF2, 1, 2, 3 }, router_mac[6] = { 2, 9, 9, 9, 9, 9 };
static u32 last_length, sent;
u32 now_ms(void) { return clock_ms; }
int nic_send_locked(const void *f, u32 n) { memcpy(last, f, n); last_length = n; sent++; return 0; }

static int failures;
#define CHECK(x) do { if (!(x)) printf("line %d: %s\n", __LINE__, #x), failures++; } while (0)
#define IP(a, b, c, d) ((const u8[4]){ a, b, c, d })
#define HAS(a, b, c, d) (!memcmp(ip_config.address, IP(a, b, c, d), 4))

static u8 f[600];
// A DHCP message; to the console from the server, or (sent = 1) from the title.
static u32 dhcp(u8 type, const u8 *xid, const u8 *address, u32 lease, int from_title)
{
    memset(f, 0, sizeof f);
    memcpy(f, mac, 6); memcpy(f + 6, router_mac, 6);
    f[12] = 8; f[14] = 0x45; f[17] = 0; f[23] = 17;
    u32 data = 300, packet = data + 28;
    f[16] = packet >> 8; f[17] = packet & 255; f[38] = (data + 8) >> 8; f[39] = (data + 8) & 255;
    f[35] = from_title ? 68 : 67; f[37] = from_title ? 67 : 68;
    u8 *d = f + 42;
    d[0] = from_title ? 1 : 2; memcpy(d + 4, xid, 4); memcpy(d + (from_title ? 12 : 16), address, 4); memcpy(d + 28, mac, 6);
    u8 options[] = { 0x63, 0x82, 0x53, 0x63, 53, 1, type, 0, 1, 4, 255, 255, 255, 0, 3, 4, 10, 0, 0, 1, 54, 4, 10, 0, 0, 1,
                     51, 4, lease >> 24, lease >> 16 & 255, lease >> 8 & 255, lease & 255, 255 };
    memcpy(d + 236, options, sizeof options);
    return 342;
}
static u32 arp(int operation, const u8 *sender_mac, const u8 *sender, const u8 *target)
{
    memset(f, 0, 60); memset(f, 0xFF, 6); memcpy(f + 6, sender_mac, 6);
    memcpy(f + 12, (u8[]){ 8, 6, 0, 1, 8, 0, 6, 4, 0, (u8)operation }, 10);
    memcpy(f + 22, sender_mac, 6); memcpy(f + 28, sender, 4); memcpy(f + 38, target, 4);
    return 60;
}
static int sent_type(void) { return last_length == 342 && last[37] == 67 ? last[42 + 242] : 0; }
static u8 *xid(void) { return last + 46; }
static int answers(const u8 *ip) { u32 n = sent; ip_input(f, arp(1, router_mac, IP(10, 0, 0, 1), ip)); return sent == n + 1 && last[21] == 2 && !memcmp(last + 28, ip, 4); }
static const u8 other[4] = { 7, 7, 7, 7 };

static u32 heard, heard_length;
static NET_PEER heard_from;
static void on_heard(const NET_PEER *from, const void *data, u32 length) { heard = *(const u8 *)data; heard_length = length; heard_from = *from; }
// A datagram of n bytes (the first one 'x') to a port.
static u32 datagram(u32 port, u32 n)
{
    memset(f, 0, sizeof f);
    memset(f, 0xFF, 6); memcpy(f + 6, router_mac, 6);
    f[12] = 8; f[14] = 0x45; f[17] = (u8)(28 + n); f[23] = 17; memcpy(f + 26, (u8[]){ 10, 0, 0, 1 }, 4); memset(f + 30, 0xFF, 4);
    f[34] = 1; f[35] = 2; f[36] = (u8)(port >> 8); f[37] = (u8)port; f[39] = (u8)(8 + n); f[42] = 'x';
    return 60;
}

int main(void)
{
    ip_start(mac, 5);
    CHECK(!answers(IP(0, 0, 0, 0)));
    // Discover, offer, request, acknowledge; the checksum.
    ip_ask(NULL);
    CHECK(sent_type() == 1);
    u32 sum = 0;
    for (int i = 14; i < 34; i += 2) sum += last[i] << 8 | last[i + 1];
    CHECK((sum & 0xFFFF) + (sum >> 16) == 0xFFFF);
    CHECK(ip_input(f, dhcp(2, xid(), IP(10, 0, 0, 9), 600, 0)) == 1);
    CHECK(sent_type() == 3 && !ip_config.source);
    CHECK(ip_input(f, dhcp(5, xid(), IP(10, 0, 0, 9), 600, 0)) == 1);
    CHECK(HAS(10, 0, 0, 9) && ip_config.source == IP_DHCP && ip_config.router[3] == 1);
    CHECK(answers(IP(10, 0, 0, 9)) && !answers(IP(10, 0, 0, 8)));
    // The title's own ARP question for our address, echoed: no answer.
    u32 n = sent;
    ip_input(f, arp(1, mac, IP(0, 0, 0, 0), IP(10, 0, 0, 9)));
    CHECK(sent == n);
    // Renewal at half the lease, kept through silence.
    clock_ms += 299000; ip_tick(); CHECK(sent == n);
    clock_ms += 2000; ip_tick(); CHECK(sent == n + 1 && sent_type() == 3);
    for (int i = 0; i < 2000; i++) clock_ms += 100, ip_tick();
    CHECK(HAS(10, 0, 0, 9) && sent < n + 20);
    // The title gets the same address, then another: that one is used, and the
    // title gets its answers too; the old one is answered for a while.
    CHECK(ip_input(f, dhcp(5, other, IP(10, 0, 0, 9), 600, 0)) == 0 && ip_config.source == IP_TITLE);
    CHECK(ip_input(f, dhcp(5, other, IP(10, 0, 0, 20), 600, 0)) == 0 && HAS(10, 0, 0, 20));
    CHECK(answers(IP(10, 0, 0, 20)) && answers(IP(10, 0, 0, 9)));
    clock_ms += 6000; CHECK(!answers(IP(10, 0, 0, 9)));
    // Not addresses: an answer to INFORM, another console's.
    ip_input(f, dhcp(5, other, IP(0, 0, 0, 0), 600, 0)); CHECK(HAS(10, 0, 0, 20));
    dhcp(5, other, IP(10, 0, 0, 30), 600, 0); f[42 + 33]++; ip_input(f, 342); CHECK(HAS(10, 0, 0, 20));
    // The title gives it back: asked for again, and a refusal gets a new one.
    n = sent;
    ip_title_sent(f, dhcp(7, other, IP(10, 0, 0, 20), 0, 1));
    ip_tick(); CHECK(sent == n);
    clock_ms += 1100; ip_tick(); CHECK(sent == n + 1 && sent_type() == 3);
    ip_input(f, dhcp(6, xid(), IP(0, 0, 0, 0), 0, 0)); CHECK(sent_type() == 1 && HAS(10, 0, 0, 20));
    ip_input(f, dhcp(2, xid(), IP(10, 0, 0, 40), 600, 0));
    ip_input(f, dhcp(5, xid(), IP(10, 0, 0, 40), 0xFFFFFFFF, 0)); CHECK(HAS(10, 0, 0, 40));
    n = sent; clock_ms += 40000000; ip_tick(); CHECK(sent == n);
    clock_ms += 4000000; ip_tick(); CHECK(sent == n + 1);  // endless: every 12 h

    // Peers: here, through the router, everyone.
    NET_PEER near = { { 10, 0, 0, 5 }, 1 }, far = { { 8, 8, 8, 8 }, 1 }, all = { { 255, 255, 255, 255 }, 1 };
    CHECK(ip_resolve(&near) && last[41] == 5);
    ip_input(f, arp(2, router_mac, near.ip, ip_config.address)); CHECK(!ip_resolve(&near) && !memcmp(near.mac, router_mac, 6));
    CHECK(ip_resolve(&far) && last[41] == 1);
    CHECK(!ip_resolve(&all) && all.mac[0] == 0xFF);

    // A datagram there and back; fragments and options are not taken.
    udp_claim(28842);
    CHECK(!udp_put(&near, 28842, "hello", 5) && last_length == 60);
    last[36] = last[34]; last[37] = last[35];
    CHECK(udp_claimed(last, 60) == 5);
    last[20] = 0x20; CHECK(udp_claimed(last, 60) == -1); last[20] = 0;
    last[14] = 0x46; CHECK(udp_claimed(last, 60) == -1); last[14] = 0x45;
    CHECK(udp_claimed(last, 46) == -1);
    CHECK(udp_put(&near, 1, f, UDP_DATA_MAX + 1) == -1);

    // Fixed: DHCP changes nothing.
    ip_set(IP(10, 0, 0, 77), IP(255, 0, 0, 0), IP(0, 0, 0, 0), IP_FIXED);
    n = sent; clock_ms += 90000000; ip_tick(); ip_input(f, dhcp(5, other, IP(10, 0, 0, 9), 600, 0));
    CHECK(sent == n && HAS(10, 0, 0, 77));

    // Damaged messages, in buffers of their exact size (the sanitizer watches).
    ip_config.source = IP_DHCP;
    for (int i = 0; i < 2000000; i++) {
        u32 length = i & 1 ? dhcp((u8)(rand() % 8), xid(), IP(10, 0, 0, 9), 600, i & 2) : arp(rand() % 3, router_mac, IP(10, 0, 0, 1), ip_config.address);
        for (int k = rand() % 6; k; k--) f[i & 4 ? 12 + rand() % 30 : rand() % length] = (u8)rand();
        if (rand() % 3 == 0) length = (u32)rand() % (length + 1);
        u8 *exact = malloc(length ? length : 1);
        memcpy(exact, f, length);
        ip_input(exact, length); udp_claimed(exact, length); ip_title_sent(exact, length);
        free(exact);
        if (i % 16 == 0) clock_ms += 500, ip_tick();
    }
    // The listener gets its port's datagrams, broadcasts too, and nobody else's.
    udp_listen(28843, on_heard);
    CHECK(ip_input(f, datagram(28843, 5)) == 1 && heard == 'x' && heard_length == 5);
    CHECK(heard_from.port == 0x102 && heard_from.ip[0] == 10 && !memcmp(heard_from.mac, router_mac, 6));
    heard = 0;
    CHECK(ip_input(f, datagram(28844, 5)) == 0 && !heard);
    udp_listen(0, NULL);
    CHECK(ip_input(f, datagram(28843, 5)) == 0 && !heard);
    printf(failures ? "%d failed\n" : "all good\n", failures);
    return failures != 0;
}
