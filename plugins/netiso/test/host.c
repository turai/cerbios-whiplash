/* Host test for aoe.c and netcore's ip.c against a running xvblade.
 * Usage: host <link> list | host <link> read <name> <lba> <count> > out
 *        host <link> find <name>
 * <link>: udp (this PC's own IP stack, servers found by broadcast),
 *   udp:<server ip>, or an interface: ip.c then runs on a raw socket (needs
 *   CAP_NET_RAW) as a console of its own with the MAC 02:00:00:00:12:34, and
 *   gets its address by DHCP.
 * In the environment: PIECE=<sectors> reads that much at a time, one after the
 * other (netiso: 512); LOSS=<percent> drops that share of the frames each way;
 * with an interface, SERVER=<ip> names the server and SAVED=<ip> is the
 * address to ask DHCP for first.
 * Build: gcc -O2 -o host host.c ../aoe.c ../../netcore/ip.c */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "../../netcore/ip.h"
#include "../aoe.h"

static int fd, own_stack, loss;
static const u8 my_mac[6] = { 2, 0, 0, 0, 0x12, 0x34 };

static int lost(void) { return loss && rand() % 100 < loss; }

static struct sockaddr_in address_of(const NET_PEER *peer)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(peer->port) };
    memcpy(&a.sin_addr, peer->ip, 4);
    return a;
}

int nic_send_locked(const void *f, u32 len)
{
    if (lost()) return 0;
    return send(fd, f, len, 0) == (ssize_t)len ? 0 : -1;
}

int udp_send(const NET_PEER *to, const void *data, u32 len)
{
    if (own_stack) return udp_put(to, AOE_PORT, data, len);
    if (lost()) return 0;
    struct sockaddr_in a = address_of(to);
    return sendto(fd, data, len, 0, (struct sockaddr *)&a, sizeof a) == (ssize_t)len ? 0 : -1;
}

int udp_recv(NET_PEER *from, void *data, u32 cap)
{
    if (!own_stack) {
        struct sockaddr_in a;
        socklen_t size = sizeof a;
        ssize_t n = recvfrom(fd, data, cap, MSG_DONTWAIT, (struct sockaddr *)&a, &size);
        if (n <= 0 || lost()) return 0;
        memcpy(from->ip, &a.sin_addr, 4);
        from->port = ntohs(a.sin_port);
        return (int)n;
    }
    static u8 f[2048];
    for (;;) {
        ssize_t n = recv(fd, f, sizeof f, MSG_DONTWAIT);
        if (n <= 0) return 0;
        if (n < 14 || !memcmp(f + 6, my_mac, 6) || (memcmp(f, my_mac, 6) && !(f[0] & 1)) || lost()) continue;
        int size = udp_claimed(f, (u32)n);
        if (size < 0) {
            ip_input(f, (u32)n);
        } else if (data && (u32)size <= cap) {
            memcpy(data, f + UDP_HEADERS, (size_t)size);
            udp_from(f, from);
            return size;
        }
    }
}

static u32 clock_in(u32 per_second)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u32)((unsigned long long)ts.tv_sec * per_second + (unsigned long long)ts.tv_nsec * per_second / 1000000000);
}
u32 now_us(void) { return clock_in(1000000); }
u32 now_ms(void) { return clock_in(1000); }
void stall_us(u32 us) { struct timespec ts = {0, us * 1000L}; nanosleep(&ts, 0); }
void copy_to_reader(void *d, const void *s, u32 n) { memcpy(d, s, n); }
void wait_for_frames(void) { sched_yield(); }
void nic_restart_if_starved(void) {}
u32 nic_tx_sequence(void) { return 0; }
int nic_frame_pending(u32 sequence) { (void)sequence; return 0; }

static void print_target(const AOE_TARGET *t, void *ctx)
{
    (void)ctx;
    printf("e%u.%u maxsec %u buffers %u %s\n", t->major, t->minor, t->max_sectors, t->buffers, t->name);
}

static int open_udp(const char *ip)
{
    int on = 1;
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on)) { perror("socket"); return -1; }
    if (!ip) return 0;
    NET_PEER server = { .port = AOE_PORT };
    if (inet_pton(AF_INET, ip, server.ip) != 1) { fprintf(stderr, "bad address %s\n", ip); return -1; }
    aoe_set_server(&server);
    return 0;
}

static int open_own_stack(const char *iface)
{
    own_stack = 1;
    fd = socket(AF_PACKET, SOCK_RAW, htons(3 /* ETH_P_ALL */));
    if (fd < 0) { perror("socket"); return -1; }
    struct ifreq r = {0};
    strncpy(r.ifr_name, iface, IFNAMSIZ - 1);
    if (ioctl(fd, SIOCGIFINDEX, &r)) { perror(iface); return -1; }
    struct sockaddr_ll sll = {.sll_family = AF_PACKET, .sll_protocol = htons(3 /* ETH_P_ALL */), .sll_ifindex = r.ifr_ifindex};
    struct packet_mreq all = {.mr_ifindex = r.ifr_ifindex, .mr_type = PACKET_MR_PROMISC};
    int room = 8 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
    if (bind(fd, (struct sockaddr *)&sll, sizeof sll) || setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &all, sizeof all)) {
        perror("bind");
        return -1;
    }

    ip_start(my_mac, now_us());
    udp_claim(AOE_PORT);
    u8 saved[4] = {0};
    if (getenv("SAVED")) inet_pton(AF_INET, getenv("SAVED"), saved);
    u32 start = now_ms();
    ip_ask(saved);
    while (!ip_config.source && now_ms() - start < 6000) {
        udp_recv(NULL, NULL, 0);
        ip_tick();
        stall_us(200);
    }
    const u8 *a = ip_config.address, *m = ip_config.mask, *g = ip_config.router;
    fprintf(stderr, "address %u.%u.%u.%u mask %u.%u.%u.%u router %u.%u.%u.%u, source %u, after %u ms\n", a[0], a[1], a[2], a[3], m[0], m[1],
            m[2], m[3], g[0], g[1], g[2], g[3], ip_config.source, now_ms() - start);
    if (!ip_config.source) return -1;
    if (getenv("SERVER")) {
        NET_PEER server = { .port = AOE_PORT };
        inet_pton(AF_INET, getenv("SERVER"), server.ip);
        for (start = now_ms(); ip_resolve(&server);) {
            if (now_ms() - start > 2000) { fprintf(stderr, "no ARP answer\n"); return -1; }
            stall_us(20000);
            udp_recv(NULL, NULL, 0);
        }
        aoe_set_server(&server);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    if (getenv("LOSS")) loss = atoi(getenv("LOSS"));
    int over_udp = !strcmp(argv[1], "udp") || !strncmp(argv[1], "udp:", 4);
    if (over_udp ? open_udp(argv[1][3] ? argv[1] + 4 : NULL) : open_own_stack(argv[1])) return 1;

    if (!strcmp(argv[2], "list")) {
        int n = aoe_list(print_target, 0, 1000);
        printf("%d targets\n", n);
        return n ? 0 : 1;
    }
    if (!strcmp(argv[2], "read") && argc == 6) {
        AOE_TARGET t;
        if (aoe_find(argv[3], &t, 2000)) { fprintf(stderr, "not found\n"); return 1; }
        fprintf(stderr, "found %s: %llu sectors, maxsec %u, buffers %u\n", t.name, (unsigned long long)t.sectors, t.max_sectors, t.buffers);
        u64 lba = strtoull(argv[4], 0, 0);
        u32 count = (u32)strtoul(argv[5], 0, 0);
        u8 *buf = malloc((size_t)count * 512);
        u32 t0 = now_us();
        u32 piece = getenv("PIECE") ? (u32)atoi(getenv("PIECE")) : count;
        for (u32 at = 0; at < count; at += piece) {
            if (aoe_read(&t, lba + at, count - at < piece ? count - at : piece, buf + (size_t)at * 512)) { fprintf(stderr, "read failed\n"); return 1; }
        }
        u32 us = now_us() - t0;
        fprintf(stderr, "read %u sectors in %u us (%.1f MB/s); resends %u, strays %u, first-resend timer %u us (highest %u)\n", count, us, count * 512.0 / (us ? us : 1), aoe_resends, aoe_strays, aoe_retry_us, aoe_retry_max_us);
        fprintf(stderr, "%u request datagrams for %u answers, round trip %u us, first answer after %u us, %.1f in flight\n", aoe_datagrams, aoe_answers,
                (u32)(aoe_round_trip_us / (aoe_round_trips ? aoe_round_trips : 1)), (u32)(aoe_first_answer_us / (aoe_reads ? aoe_reads : 1)),
                (double)aoe_in_flight / (aoe_answers ? aoe_answers : 1));
        fwrite(buf, 512, count, stdout);
        return 0;
    }
    if (!strcmp(argv[2], "find") && argc == 4) {
        AOE_TARGET t;
        int r = aoe_find(argv[3], &t, 1000);
        printf("%s\n", r ? "not found" : "found");
        return r ? 1 : 0;
    }
    return 2;
}
