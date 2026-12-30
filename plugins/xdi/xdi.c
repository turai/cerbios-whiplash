// xdi.dll: the running title's picture and sound over the network, for a PC
// with apps/xdi (the name after NDI, which does the same for studios). Small
// and cheap rather than pretty: 320x240 at 30 frames a second by default, as
// DXT1 blocks, only those that changed (encode.c), and the sound as it is.
//
// Without a viewer it costs nothing but a look at the network a few times a
// second. One viewer at a time (protocol.h). Memory for the pictures is taken
// when one comes and given back when it goes.
//
// One thread does it all, at the top of the normal priorities: its work is a
// few milliseconds a frame in small pieces, and the sound must be looked at
// every few milliseconds.
//
// plugins.ini:
//     XDI = False       off, without deleting the plugin
//     XDI_FPS = 30      5 to 60
//     XDI_LINES = 240   the picture's height, 120 to 480; the width follows
//     XDI_GPU = False   the CPU shrinks the picture (capture.c), for tests
#include "xdi.h"
#include "../ini.h"
#include "../plugin.h"
#define NETCORE_CLIENT_IMPLEMENTATION
#include "../netcore/client.h"

#define SERVICE_MS 200      // looking for a viewer's hello
#define REFRESH_MS 2000     // all blocks are sent again within
#define IN_FLIGHT 8         // our packets in the NIC's ring of 32 at most: netiso and the title need it too
#define EARLY_MS 4          // a frame is asked for this long before it is due: the title's next present may be its last chance

static ULONG fps = 30, lines = 240;
static bool gpu_scale = true;

static u32 div64(u64 n, u32 d)
{
    u32 high = (u32)(n >> 32) % d, q, r;
    __asm__("divl %4" : "=a"(q), "=d"(r) : "a"((u32)n), "d"(high), "rm"(d));
    return q;
}
u32 now_ms(void) { return div64(KeQueryInterruptTime(), 10000); }  // not KeTickCount: the overlay sets it back

void sleep_ms(u32 ms)
{
    LARGE_INTEGER interval = { .QuadPart = -10000LL * ms };
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

// --- the viewer ----------------------------------------------------------------------

static NET_PEER viewer;                    // the thread's
static bool watched;
static struct {                            // on_hello's, interrupts off
    NET_PEER from;
    volatile u32 count, at_ms;
} heard;

static bool same_peer(const NET_PEER *a, const NET_PEER *b)
{
    return a->port == b->port && !((a->ip[0] ^ b->ip[0]) | (a->ip[1] ^ b->ip[1]) | (a->ip[2] ^ b->ip[2]) | (a->ip[3] ^ b->ip[3]));
}

static void on_hello(const NET_PEER *from, const void *data, u32 length)
{
    const u32 *words = data;
    if (length < 8 || words[0] != XDI_HELLO || words[1] != XDI_VERSION) return;
    u32 now = now_ms();
    if (heard.count && now - heard.at_ms < XDI_VIEWER_MS && !same_peer(from, &heard.from)) return;  // somebody else watches
    heard.from = *from;
    heard.at_ms = now;
    heard.count++;
}

static u32 waited_us;  // for the NIC

void send_packet(const void *packet, u32 bytes)
{
    static u32 sequence[IN_FLIGHT], next;
    u32 start = now_us();
    for (int i = 0; i < 20 && nic_frame_pending(sequence[next]); i++) sleep_ms(1);
    waited_us += now_us() - start;
    sequence[next] = nic_tx_sequence();
    next = (next + 1) % IN_FLIGHT;
    netcore->udp_send_from(XDI_PORT, &viewer, packet, bytes);
}

static u32 encode_us, frames;

static void send_status(void)
{
    MM_STATISTICS memory = { .Length = sizeof memory };
    XdiStatus s = { .magic = XDI_STATUS, .version = XDI_VERSION, .state = (u8)capture.state, .gpu_scaled = capture.gpu_scaled, .fps = (u8)fps,
                    .source_width = (u16)capture.source_width, .source_height = (u16)capture.source_height,
                    .width = (u16)capture.width, .height = (u16)capture.height, .encode_us = encode_us, .frames = frames };
    if (NT_SUCCESS(MmQueryStatistics(&memory))) s.free_kb = memory.AvailablePages * 4;
    send_packet(&s, sizeof s);
}

// --- a frame ----------------------------------------------------------------------------

static Encoder *encoder;  // from the pool while somebody watches, with sent behind it
static u32 sent_width, sent_height;
static bool all;          // the viewer has nothing yet
static u32 refresh_row;

static bool make_encoder(void)
{
    if (encoder && sent_width == capture.width && sent_height == capture.height) return true;
    if (encoder) ExFreePool(encoder);
    encoder = ExAllocatePool(sizeof *encoder + capture.width / 4 * (capture.height / 4) * 8);
    if (!encoder) {
        capture.state = XDI_NO_MEMORY;
        return false;
    }
    *encoder = (Encoder){ .sent = (u32 *)(encoder + 1), .send = send_packet };
    sent_width = capture.width, sent_height = capture.height;
    all = true;
    refresh_row = 0;
    return true;
}

static void send_frame(void)
{
    if (!make_encoder()) return;
    u32 rows = capture.height / 4, again = rows * 1000 / (REFRESH_MS * fps) + 1, spent = 0, waited = waited_us;
    encode_begin(encoder, frames, now_ms(), capture.width, capture.height);
    for (u32 row = 0; row < rows; row++) {
        bool refresh = (row + rows - refresh_row) % rows < again;
        u32 pitch, start = now_us();
        const u16 *pixels = capture_lines(row, &pitch);
        encode_row(encoder, pixels, pitch, row, all || refresh);
        spent += now_us() - start;
        if (row % 16 == 15) {
            u32 before = waited_us;
            sound_poll();
            waited += waited_us - before;
        }
    }
    waited = waited_us - waited;
    encode_end(encoder);
    refresh_row = (refresh_row + again) % rows;
    all = false;
    encode_us = spent - waited;
    frames++;
}

static void viewer_came(void)
{
    viewer = heard.from;
    watched = true;
    all = true;
    frames = 0;
    note("a viewer at %u.%u.%u.%u:%u", viewer.ip[0], viewer.ip[1], viewer.ip[2], viewer.ip[3], viewer.port);
    sound_start();
}

static bool viewer_went(void)  // false: the GPU may still write to the picture
{
    if (!capture_free()) return false;
    if (encoder) ExFreePool(encoder);
    encoder = NULL;
    watched = false;
    note("the viewer is gone after %u frames", frames);
    return true;
}

static VOID NTAPI worker(PVOID context)
{
    (void)context;
    KeSetPriorityThread(KeGetCurrentThread(), 14);
    u32 serviced = 0, seen = 0, due = 0;
    bool listening = false;
    for (;;) {
        sleep_ms(watched ? 1 : SERVICE_MS);
        if (!nic_up()) continue;  // no link when the title started: until netiso or the next title brings it up
        if (!listening) {
            if (ip_up()) continue;
            netcore->listen(XDI_PORT, on_hello);
            listening = true;
            note("listening at %u.%u.%u.%u", netcore->ip->address[0], netcore->ip->address[1], netcore->ip->address[2], netcore->ip->address[3]);
        }
        u32 now = now_ms();
        if (now - serviced >= SERVICE_MS) {
            serviced = now;
            netcore->ip_service();  // looks through the received frames, too
            capture_chain();
        }

        u32 count = heard.count;
        if (count != seen) {
            seen = count;
            if (!watched || !same_peer(&viewer, &heard.from)) viewer_came();
            send_status();
        }
        if (!watched) continue;
        if (now - heard.at_ms >= XDI_VIEWER_MS) {
            if (viewer_went()) continue;
        }

        sound_poll();
        if (capture_ready()) {
            send_frame();
            capture_done();
        } else {
            capture_failed();  // tells the log
        }
        now = now_ms();
        if ((LONG)(now + EARLY_MS - due) >= 0 && capture_ask(lines, gpu_scale)) {
            due += 1000 / fps;
            if ((LONG)(now - due) > 0) due = now;  // the title is slower: no catching up
        }
    }
}

// The NIC is brought up here only with a link, as perf and netiso do: without
// one that takes seconds. The title's network then runs on netcore's virtual NIC.
static void start_network(void)
{
    if (nic_up()) return;
    bool link = false;
    for (int i = 0; i < 5 && !link; i++) {
        if (i) KeStallExecutionProcessor(10000);
        link = PhyGetLinkState(TRUE) & XNET_ETHERNET_LINK_ACTIVE;
    }
    int result = link ? nic_init() : -1;
    if (result) note("network: %s", link ? "NOT started" : "no link at the start, no stream before the next title");
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    char *ini = ini_load();
    bool on = ini_bool(ini, "XDI", true);
    ini_number(ini_value(ini, "XDI_FPS"), &fps);
    ini_number(ini_value(ini, "XDI_LINES"), &lines);
    gpu_scale = ini_bool(ini, "XDI_GPU", true);
    ini_free(ini);
    if (!on) return STATUS_UNSUCCESSFUL;
    fps = fps < 5 ? 5 : fps > 60 ? 60 : fps;
    lines = lines < 120 ? 120 : lines > 480 ? 480 : lines;

    if (netcore_attach() || netcore->version < 4) {
        note("netcore.dll is not loaded or older than this: nothing to send with");
        return STATUS_UNSUCCESSFUL;
    }
    start_network();
    encode_init();
    capture_start();
    HANDLE thread;
    NTSTATUS status = PsCreateSystemThread(&thread, NULL, worker, NULL, FALSE);
    if (!NT_SUCCESS(status)) return status;  // the hook alone does nothing
    NtClose(thread);
    note("loaded at %x: %u lines, %u fps", (ULONG)info->base, lines, fps);
    return STATUS_SUCCESS;
}
