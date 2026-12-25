#include "aoe.h"

// AoE messages (ATA over Ethernet v1) in UDP datagrams: one message each, from
// the AoE header on.
#define AOE_HEADER 10
#define ATA_HEADER 22
#define CONFIG_HEADER 18
#define FLAG_RESPONSE 0x08
#define FLAG_ERROR 0x04
#define COMMAND_ATA 0
#define COMMAND_CONFIG 1
// xvblade's own: a read by bytes, for more in a datagram than two whole sectors. Request: length at 12, offset at 14 (8 bytes);
// answer: error at 10, length at 12, data from 14.
// One request per read: with one request for up to 16 reads the answers came
// in bursts, and reading got slower (5.4 MB/s instead of 6, 2026-12-22).
#define COMMAND_READ 0xF0
#define READ_REQUEST 22
#define READ_HEADER 14
// The most the XDK's own network stack takes in a packet (its docs; it also
// announces it as its TCP segment size). 1456 filled the frame, and the NIC then
// lost frames during loads: 3.6 MB/s where 1024 gave 5.2 (Halo 2, 2026-12-22).
#define READ_BYTES 1304
#define BYTE_READS_VERSION 2
#define ATA_IDENTIFY 0xEC
#define ATA_READ_EXT 0x24
#define ATA_LBA48 0x40
#define ATA_STATUS_ERROR 0x01
#define WINDOW_MAX 64  // requests in flight (the server may allow fewer); 16 capped ~4.8 MB/s at a 3 ms round trip
#define BURST 8  // the request window to start with; see aoe_read
#define WINDOW_MIN 2
#define RETRY_US 30000
// Reads: the first resend comes soon, later ones back off to 200 ms. On the
// wifi-bridged test console a request is now and then held on its way out
// until the next frame follows it (xvblade -t saw the first copy arrive
// together with the resend, ~200 ms late, while the console's NIC had sent it
// at once); the resend is that next frame. A resend reaching the server while
// it still reads the disk joins that read rather than being answered twice.
// "Soon" follows the measured round trip, as TCP's retransmission timer does:
// a fixed 25 ms suited small scattered reads (GTA, ~3 ms round trips) but
// fired on ~1% of requests in bulk loads (Halo 2: 64 in flight, ~10 ms each
// behind the others, more in wifi bursts), each then answered twice. It
// still never goes under 25 ms: at 15 ms GTA sent 6x the resends (most of
// them joining the server's disk reads) for no gain in read times.
#define READ_MIN_RETRY_US 25000
#define READ_RETRY_US 200000
#define RETRIES 20
#define LIST_TAG 2
#define FIND_TAG 1

static u8 tx[CONFIG_HEADER + AOE_NAME_MAX];
// Datagrams are received 2 bytes past a dword boundary, as they lie in the
// NIC's buffers; the sectors in them are then on one.
#define RX_SIZE 1472
static _Alignas(4) u8 rx_buffer[RX_SIZE + 4];
static u8 *const rx = rx_buffer + 2;
static NET_PEER sender;  // of the datagram in rx
u32 aoe_resends;  // read requests sent again after no answer within RETRY_US
u32 aoe_strays;   // ATA responses matching no request in flight (late duplicates, mix-ups)
u32 aoe_short;    // responses shorter than the data asked for
u32 aoe_datagrams, aoe_round_trips, aoe_reads, aoe_answers;
u64 aoe_round_trip_us, aoe_first_answer_us, aoe_in_flight;
static u32 next_tag = 0x10000;
// Where servers are looked for: everyone, or the one set.
static NET_PEER query_to = { { 255, 255, 255, 255 }, AOE_PORT, { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } };

void aoe_set_server(const NET_PEER *server) { query_to = *server; }


static void put16(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static u16 get16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static void put32(u8 *p, u32 v) { put16(p, (u16)(v >> 16)); put16(p + 2, (u16)v); }
static u32 get32(const u8 *p) { return (u32)get16(p) << 16 | get16(p + 2); }
static void zero(void *d, u32 n) { for (u8 *p = d; n--;) *p++ = 0; }
static void copy(void *d, const void *s, u32 n) { u8 *a = d; for (const u8 *b = s; n--;) *a++ = *b++; }

// Starts a message in tx: the AoE header, the rest zero.
static void build_header(u16 major, u8 minor, u8 command, u32 tag, u32 length)
{
    zero(tx, length);
    tx[0] = 0x10;
    put16(tx + 2, major);
    tx[4] = minor;
    tx[5] = command;
    put32(tx + 6, tag);
}

static void send_ata(const AOE_TARGET *t, u32 tag, u8 command, u64 lba, u8 count)
{
    build_header(t->major, t->minor, COMMAND_ATA, tag, ATA_HEADER);
    tx[10] = ATA_LBA48;
    tx[12] = count;
    tx[13] = command;
    for (int i = 0; i < 6; i++) tx[14 + i] = (u8)(lba >> (8 * i));
    udp_send(&t->server, tx, ATA_HEADER);
}

static void send_read(const AOE_TARGET *t, u32 tag, u64 offset, u32 length)
{
    aoe_datagrams++;
    if (!t->byte_reads) {
        send_ata(t, tag, ATA_READ_EXT, offset >> 9, (u8)(length >> 9));
        return;
    }
    build_header(t->major, t->minor, COMMAND_READ, tag, READ_REQUEST);
    put16(tx + 12, (u16)length);
    put32(tx + 14, (u32)(offset >> 32));
    put32(tx + 18, (u32)offset);
    udp_send(&t->server, tx, READ_REQUEST);
}

static int receive_response(u32 *length)
{
    for (;;) {
        int n = udp_recv(&sender, rx, RX_SIZE);
        if (n <= 0) return 0;
        if (n < AOE_HEADER || !(rx[0] & FLAG_RESPONSE)) continue;
        *length = (u32)n;
        return 1;
    }
}

static int is_config_reply(u32 length)
{
    return rx[5] == COMMAND_CONFIG && !(rx[0] & FLAG_ERROR) && length >= CONFIG_HEADER;
}

static void send_config(const NET_PEER *to, u8 subcommand, const void *text, u32 length, u32 tag)
{
    build_header(0xFFFF, 0xFF, COMMAND_CONFIG, tag, CONFIG_HEADER + length);
    tx[15] = 0x10 | subcommand;
    put16(tx + 16, (u16)length);
    copy(tx + CONFIG_HEADER, text, length);
    udp_send(to, tx, CONFIG_HEADER + length);
}

static void send_config_query(u8 subcommand, const char *text, u32 tag)
{
    u32 length = 0;
    while (text[length] && length < AOE_NAME_MAX) length++;
    send_config(&query_to, subcommand, text, length, tag);
}

static void read_target(AOE_TARGET *t, u32 length)
{
    t->server = sender;
    t->major = get16(rx + 2);
    t->minor = rx[4];
    t->buffers = get16(rx + 10);
    t->max_sectors = rx[14] ? rx[14] : 2;
    t->byte_reads = get16(rx + 12) >= BYTE_READS_VERSION;

    // "<name>" or "<name>\0<title>\0<title id>" (xvblade with the game's title)
    const u8 *string = rx + CONFIG_HEADER;
    u32 total = get16(rx + 16), name_length = 0;
    if (total > length - CONFIG_HEADER) total = length - CONFIG_HEADER;
    while (name_length < total && string[name_length]) name_length++;
    copy(t->name, string, name_length > AOE_NAME_MAX ? AOE_NAME_MAX : name_length);
    t->name[name_length > AOE_NAME_MAX ? AOE_NAME_MAX : name_length] = 0;

    u32 at = name_length + 1, title_length = 0;
    while (at + title_length < total && string[at + title_length]) title_length++;
    if (at > total || title_length > AOE_TITLE_MAX) title_length = 0;
    copy(t->title, string + at, title_length);
    t->title[title_length] = 0;
    t->title_id = 0;
    for (u32 k = at + title_length + 1; title_length && k < total && k < at + title_length + 9; k++) {
        u8 c = string[k];
        u32 digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
        if (digit > 15) break;
        t->title_id = t->title_id << 4 | digit;
    }
    t->sectors = 0;
}

static int ata_command(const AOE_TARGET *t, u8 command, u64 lba, u8 count, void *data, u32 want)
{
    for (int attempt = 0; attempt < RETRIES; attempt++) {
        u32 tag = ++next_tag;
        send_ata(t, tag, command, lba, count);

        u32 start = now_us(), length;
        while (now_us() - start < RETRY_US * (attempt + 1)) {
            if (!receive_response(&length)) {
                stall_us(20);
                continue;
            }
            if (get32(rx + 6) != tag || rx[5] != COMMAND_ATA) continue;
            if (rx[0] & FLAG_ERROR || rx[13] & ATA_STATUS_ERROR || length < ATA_HEADER + want) return -1;
            copy(data, rx + ATA_HEADER, want);
            return 0;
        }
    }
    return -1;
}

static int same_name(const char *a, const char *b)
{
    while (*a && *a == *b) a++, b++;
    return !*a && !*b;
}

static u64 identify_sectors(const u8 *id)
{
    u64 lba48 = 0;
    for (int word = 103; word >= 100; word--) lba48 = lba48 << 16 | (u16)(id[word * 2] | id[word * 2 + 1] << 8);
    u64 lba28 = (u32)(id[120] | id[121] << 8 | id[122] << 16 | (u32)id[123] << 24);
    return lba48 ? lba48 : lba28;
}

int aoe_find(const char *name, AOE_TARGET *t, u32 timeout_ms)
{
    u32 start = now_us(), last_query = start - 1000000, length;
    while (now_us() - start < timeout_ms * 1000u) {
        if (now_us() - last_query >= 250000) {
            send_config_query(1, name, FIND_TAG);
            last_query = now_us();
        }
        if (!receive_response(&length)) {
            stall_us(50);
            continue;
        }
        if (!is_config_reply(length)) continue;

        read_target(t, length);
        if (!same_name(name, t->name)) continue;

        u8 id[512];
        if (ata_command(t, ATA_IDENTIFY, 0, 1, id, sizeof id)) return -1;
        t->sectors = identify_sectors(id);
        t->first_sector = 0;
        return 0;
    }
    return -1;
}

// The list is asked for in pages, "\0<first, 4 hex><count, 4 hex>" in the
// query: hundreds of answers at once overran the NIC's buffers (430 of 600
// images arrived, 2026-12-23). An answer then ends in "\0<its place, 4 hex>
// <how many images, 4 hex>". A server without pages (xvblade before
// 2026-12-23) answers any query with all its images.
#define PAGE 32
#define LIST_MAX 512      // images listed at most from servers without pages
#define SERVERS_MAX 4     // with pages
#define DISCOVERY_MS 300  // enough when only servers with pages answered; a plain list takes the whole timeout
#define PAGE_TRIES 8
#define PAGE_TRY_US 100000

static void send_list_query(const NET_PEER *to, u32 first)
{
    u32 numbers = first << 16 | PAGE;
    u8 text[9] = { 0 };
    for (int i = 0; i < 8; i++) text[1 + i] = "0123456789ABCDEF"[numbers >> (28 - 4 * i) & 15];
    send_config(to, 0, text, sizeof text, LIST_TAG);
}

// The place of the image in rx and how many its server has; false: no pages there.
static bool page_place(u32 length, u32 *place, u32 *total)
{
    const u8 *string = rx + CONFIG_HEADER;
    u32 size = get16(rx + 16), at = 0, numbers = 0;
    if (size > length - CONFIG_HEADER) size = length - CONFIG_HEADER;
    for (int ends = 0; ends < 3; at++) {
        if (at >= size) return false;
        if (!string[at]) ends++;
    }
    if (size - at != 8) return false;
    for (; at < size; at++) {
        u8 c = string[at];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
        numbers = numbers << 4 | (u32)(c <= '9' ? c - '0' : c - 'A' + 10);
    }
    *place = numbers >> 16, *total = numbers & 0xFFFF;
    return true;
}

static bool same_server(const NET_PEER *a, const NET_PEER *b)
{
    for (int i = 0; i < 4; i++)
        if (a->ip[i] != b->ip[i]) return false;
    return a->port == b->port;
}

static int list_pages(const NET_PEER *server, u32 total, void (*found)(const AOE_TARGET *t, void *context), void *context)
{
    int count = 0;
    for (u32 first = 0; first < total; first += PAGE) {
        u32 got = 0, length, place, now_total;
        for (int tries = 0; tries < PAGE_TRIES; tries++) {
            u32 wanted = total - first >= PAGE ? 0xFFFFFFFFu : (1u << (total - first)) - 1, start = now_us();
            if ((got & wanted) == wanted) break;
            send_list_query(server, first);
            while ((got & wanted) != wanted && now_us() - start < PAGE_TRY_US) {
                if (!receive_response(&length)) {
                    wait_for_frames();
                    continue;
                }
                if (!is_config_reply(length) || get32(rx + 6) != LIST_TAG || !same_server(&sender, server) ||
                    !page_place(length, &place, &now_total) || place - first >= PAGE || got & 1u << (place - first)) continue;
                AOE_TARGET t;
                read_target(&t, length);
                got |= 1u << (place - first);
                found(&t, context);
                count++;
            }
        }
        if (!got) break;  // the server is gone, or has fewer images by now
    }
    return count;
}

// Asked again all along: right after the NIC comes up the first frame is often
// lost (link or switch port still settling), and a reply can be lost or late.
// So a server answers more than once: its images are told apart by address.
int aoe_list(void (*found)(const AOE_TARGET *t, void *context), void *context, u32 timeout_ms)
{
    u32 start = now_us(), last_query = start - 1000000, length;
    u32 seen[LIST_MAX], totals[SERVERS_MAX], servers = 0;
    NET_PEER server[SERVERS_MAX];
    int count = 0;
    while (now_us() - start < (servers && !count ? DISCOVERY_MS : timeout_ms) * 1000u) {
        if (now_us() - last_query >= 250000) {
            send_list_query(&query_to, 0);
            last_query = now_us();
        }
        if (!receive_response(&length)) {
            wait_for_frames();
            continue;
        }
        if (!is_config_reply(length) || get32(rx + 6) != LIST_TAG) continue;

        u32 place, total;
        if (page_place(length, &place, &total)) {
            u32 s = 0;
            while (s < servers && !same_server(&server[s], &sender)) s++;
            if (s == servers && servers < SERVERS_MAX) server[servers] = sender, totals[servers++] = total;
            continue;
        }
        AOE_TARGET t;
        read_target(&t, length);
        u32 id = (u32)t.major << 8 | t.minor;
        bool duplicate = false;
        for (int i = 0; i < count; i++)
            if (seen[i] == id) duplicate = true;
        if (duplicate || count == LIST_MAX) continue;
        seen[count] = id;
        found(&t, context);
        count++;
    }
    for (u32 s = 0; s < servers; s++) count += list_pages(&server[s], totals[s], found, context);
    return count;
}

u32 aoe_unsent;
// Smoothed round trip of read requests and its mean deviation (RFC 6298, in
// microseconds), from requests answered without a resend.
static u32 srtt_us = 5000, rttvar_us = 2500;
u32 aoe_retry_us, aoe_retry_max_us;  // the first-resend timer now, and its highest

static void measure_round_trip(u32 sample)
{
    aoe_round_trips++;
    aoe_round_trip_us += sample;
    u32 deviation = sample > srtt_us ? sample - srtt_us : srtt_us - sample;
    rttvar_us = rttvar_us - rttvar_us / 4 + deviation / 4;
    srtt_us = srtt_us - srtt_us / 8 + sample / 8;
}

static u32 first_retry_us(void)
{
    u32 us = srtt_us + 4 * rttvar_us;
    if (us < READ_MIN_RETRY_US) us = READ_MIN_RETRY_US;
    if (us > READ_RETRY_US) us = READ_RETRY_US;
    aoe_retry_us = us;
    if (us > aoe_retry_max_us) aoe_retry_max_us = us;
    return us;
}

u32 aoe_window = BURST, aoe_window_min = BURST, aoe_window_max = BURST;  // requests allowed in flight: now, lowest, highest
u32 aoe_most_tries, aoe_slowest_us;  // since the caller last cleared them

typedef struct {
    u32 tag, sent_at, first_sent_at, first, count, frame;  // first and count in bytes
    u8 tries;
} Request;

static u32 retry_after(u8 tries, u32 first)
{
    u32 us = first;
    for (u8 i = 1; i < tries && us < READ_RETRY_US; i++) us *= 2;
    return us < READ_RETRY_US ? us : READ_RETRY_US;
}

int aoe_read(const AOE_TARGET *t, u64 lba, u32 sectors, void *buffer)
{
    Request requests[WINDOW_MAX];
    u32 window = t->buffers ? t->buffers : 4;
    if (window > WINDOW_MAX) window = WINDOW_MAX;
    u32 count = sectors * 512, per_frame = t->byte_reads ? READ_BYTES : t->max_sectors * 512u;
    u8 command = t->byte_reads ? COMMAND_READ : COMMAND_ATA;
    u32 header = t->byte_reads ? READ_HEADER : ATA_HEADER;
    u32 queued = 0, done = 0, in_flight = 0, length, began = now_us();
    // The server answers a window of requests back to back at the NAS's
    // gigabit, and the switch queues that for the console's 100 Mbit port; a
    // full window (64 KB) overflowed it and dropped frames, both ours (4367
    // resends in a Halo 2 lobby) and the title's (system link). Capping the
    // window at 8 took resends to 151. Growing it by one per answer within
    // each read still reached 64 and lost 14-23% of requests, and with them
    // the other console's game frames: system link lagged. So the window is
    // run as TCP's congestion window: one more after a whole window of
    // answers, halved when a request goes unanswered, and kept across reads.
    u32 allowed = aoe_window < window ? aoe_window : window;
    static u32 answers;      // toward the next growth step, across reads (small reads too)
    static u32 halved_at;    // requests lost to one overflow time out together: halve once per timeout
    u8 *out = buffer;
    for (u32 i = 0; i < WINDOW_MAX; i++) requests[i].count = 0;

    while (done < count) {
        for (u32 i = 0; i < window && queued < count && in_flight < allowed; i++) {
            Request *r = &requests[i];
            if (r->count) continue;
            u32 left = count - queued;
            *r = (Request){ ++next_tag, 0, 0, queued, left < per_frame ? left : per_frame, 0, 0 };
            queued += r->count;
            in_flight++;
        }

        u32 now = now_us(), first = first_retry_us();
        for (u32 i = 0; i < window; i++) {
            Request *r = &requests[i];
            if (!r->count || (r->tries && now - r->sent_at < retry_after(r->tries, first))) continue;
            if (r->tries >= RETRIES) return -1;
            if (r->tries) {
                aoe_resends++;
                if (now - halved_at >= first) {
                    halved_at = now;
                    answers = 0;
                    aoe_window = aoe_window / 2 > WINDOW_MIN ? aoe_window / 2 : WINDOW_MIN;
                    if (aoe_window < aoe_window_min) aoe_window_min = aoe_window;
                    allowed = aoe_window < window ? aoe_window : window;
                }
                if (nic_frame_pending(r->frame)) aoe_unsent++;
                nic_restart_if_starved();
            }
            r->frame = nic_tx_sequence();
            if (!r->tries) r->first_sent_at = now;
            r->sent_at = now;
            r->tries++;
            send_read(t, r->tag, (lba << 9) + r->first, r->count);
        }

        u32 start = now_us();
        int received = 0;
        while (in_flight && now_us() - start < 2000) {
            if (!receive_response(&length)) {
                if (received) break;
                // Wait rather than spin: the NIC keeps receiving into its
                // ring, and the title gets the CPU as it would during DMA.
                wait_for_frames();
                continue;
            }
            if (rx[5] != command) continue;

            u32 tag = get32(rx + 6);
            u32 i = 0;
            for (; i < window; i++) {
                Request *r = &requests[i];
                if (!r->count || r->tag != tag) continue;
                if (rx[0] & FLAG_ERROR || (t->byte_reads ? rx[10] : rx[13] & ATA_STATUS_ERROR)) return -1;
                if (length < header + r->count) {
                    aoe_short++;
                    break;
                }
                u32 answered = now_us();
                if (r->tries == 1) measure_round_trip(answered - r->sent_at);  // Karn: never from resent ones
                if (r->tries > aoe_most_tries) aoe_most_tries = r->tries;
                if (answered - r->first_sent_at > aoe_slowest_us) aoe_slowest_us = answered - r->first_sent_at;
                copy_to_reader(out + r->first, rx + header, r->count);
                if (!done) aoe_reads++, aoe_first_answer_us += answered - began;
                aoe_answers++;
                aoe_in_flight += in_flight;
                done += r->count;
                r->count = 0;
                in_flight--;
                if (++answers >= aoe_window) {
                    answers = 0;
                    if (aoe_window < WINDOW_MAX) aoe_window++;
                    if (aoe_window > aoe_window_max) aoe_window_max = aoe_window;
                    allowed = aoe_window < window ? aoe_window : window;
                }
                received = 1;
                break;
            }
            if (i == window) aoe_strays++;
        }
    }
    return 0;
}
