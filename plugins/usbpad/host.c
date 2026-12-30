// usbpad's own driver for the real USB0, reached through its alias page
// (the title's accesses go to vohci.c), and for USB1, which has the fifth
// port and which titles leave alone.
//
// Nothing here uses the controller's interrupt: host_poll runs every
// millisecond from the timer DPC and looks at the EDs. A thread
// (host_thread) watches the root ports and hubs, enumerates what appears,
// and starts each pad's interrupt endpoints; host_poll moves their reports
// through pads.c into pads[].
//
// Schedule: the HCCA's 32 interrupt slots all point at one skipped anchor
// ED, so every interrupt ED linked behind it is polled every frame; the
// control list is another skipped anchor with each device's EP0 ED behind
// it, and the bulk list is a third for drives (usbdrive, api.h version 6).
// Transfers use the usual dummy-TD scheme (an ED is idle when HeadP ==
// TailP). EDs and TDs only get appended, so the controller never sees a
// half-built entry. USB1 has an HCCA, a control and a bulk list of its own.
#include "usbpad.h"
#include "g726.h"
#include "pads.h"

#define REG(offset) (*(volatile u32 *)(USB0_ALIAS + (offset)))
#define HC_CONTROL 0x04
#define HC_COMMAND 0x08
#define HC_STATUS 0x0C
#define HC_ENABLE 0x10
#define HC_DISABLE 0x14
#define HC_HCCA 0x18
#define HC_CONTROL_HEAD 0x20
#define HC_CONTROL_CURRENT 0x24
#define HC_BULK_HEAD 0x28
#define HC_BULK_CURRENT 0x2C
#define HC_FM_INTERVAL 0x34
#define HC_PERIODIC_START 0x40
#define HC_RH_A 0x48
#define HC_RH_B 0x4C
#define HC_RH_STATUS 0x50
#define HC_PORT(n) (0x54 + 4 * (n))

#define PORT_CCS 0x01
#define PORT_PES 0x02
#define PORT_PRS 0x10
#define PORT_LSDA 0x200
#define PORT_PSS 0x04       // write: SetPortSuspend
#define PORT_POCI 0x08      // write: ClearSuspendStatus (resume)
#define PORT_CSC 0x10000
#define PORT_PSSC 0x40000
#define PORT_PRSC 0x100000

#define ED_SKIP 0x4000
#define ED_LOW_SPEED 0x2000
#define ED_ISO_FORMAT 0x8000
#define TD_ROUNDING 0x40000
#define TD_SETUP 0
#define TD_OUT (1u << 19)
#define TD_IN (2u << 19)
#define TD_NO_INTERRUPT (7u << 21)
#define TD_DATA0 (2u << 24)
#define TD_DATA1 (3u << 24)
#define TD_NOT_ACCESSED (15u << 28)

#define MAX_DEVICES 16

// The front ports are not numbered like the controller's root ports: front 1,
// 2, 3, 4 are root ports 3, 4, 1, 2 (measured: a pad in front port 1 showed up
// on root port 3, one in front port 4 on root port 2). pads[] and the virtual
// controller go by root port, as the title does; what people see (the log,
// player lights) goes by front port.
#define FRONT(root) ((root) < PLAYERS ? ((root) + 2) & 3 : (root))

/* The fifth port: the chip's second controller, USB1, has a port that no
 * console brings out; with a socket soldered on, it is root port 4 here and
 * port 5 to people. Drives and hubs only: there is no fifth player. USB1's
 * other port is not used. */
#define FIFTH PLAYERS
#define ROOTS (PLAYERS + 1)
#define ALL_ROOTS 0x1Fu
#define REG1(offset) (*(volatile u32 *)(USB1 + (offset)))
#define ROOT_PORT(root) (*((root) == FIFTH ? &REG1(HC_PORT(0)) : &REG(HC_PORT(root))))
static bool fifth;  // USB1 runs
static bool quiet;  // no log lines: a slow retry of its port (check_root)

#define TDS_PER_ED 4
#define BULK_DEVICES 2
#define BULK_TDS 12  // 64 KB at two pages a TD (9 if it does not start a page), a command before or a status after it, the dummy

typedef struct { volatile u32 flags, tail, head, next; } Ed;
typedef struct { volatile u32 flags, buffer, next, end; } Td;

typedef struct __attribute__((aligned(16))) {
    Ed ed;
    Td td[TDS_PER_ED];
    u32 dummy;                          // index of the TD the ED's TailP points at
    u32 first, count;                   // the transfer in flight: TD indexes
} Pipe;

// A drive's: more TDs, and how long each one's data is.
typedef struct __attribute__((aligned(16))) {
    Ed ed;
    Td td[BULK_TDS];
    u32 dummy, first, count;
    u16 length[BULK_TDS];
} BulkPipe;

// One allocation, physically contiguous: the HCCAs first (256-byte aligned).
// [2]: USB0's, USB1's (ON_USB1).
typedef struct {
    u32 hcca[2][64];
    Pipe control_anchor[2], interrupt_anchor;
    Pipe iso_anchor;  // ends the interrupt EDs; the isochronous ones (pad sound) follow it
    Pipe control[MAX_DEVICES];
    Pipe in[MAX_DEVICES], out[MAX_DEVICES];
    u8 setup[8];
    u8 control_data[512];
    u8 in_data[MAX_DEVICES][64];
    u8 out_data[MAX_DEVICES][64];
    Pipe headset_in[PLAYERS], headset_out[PLAYERS];  // 360 pads' headsets
    u8 headset_in_data[PLAYERS][32], headset_out_data[PLAYERS][32];
    Pipe bulk_anchor[2];
    BulkPipe bulk_in[BULK_DEVICES], bulk_out[BULK_DEVICES];
} Memory;

static Memory *memory;
static u32 memory_physical;

static u32 physical(const volatile void *p) { return memory_physical + (u32)((const u8 *)p - (const u8 *)memory); }

typedef struct {
    bool used;
    u8 address, root_port, hub, hub_port;  // hub: index+1 of the device it hangs off, 0 on a root port
    bool low_speed;
    u8 max_packet0;
    int kind;            // pads.h
    int player;          // -1: none
    u8 in_endpoint, in_size, out_endpoint, out_size;
    bool in_running, in_queued;
    u8 in_interval, in_wait;  // ms between reads (the endpoint's bInterval), ms left
    u32 out_serial;      // pads[].rumble_serial last sent
    PadState state;      // the translator's
    // hubs
    u8 ports;
    u16 connected;       // hub ports with a device on them
    // sound: a DualSense's USB audio streaming interfaces, alternate setting with 16-bit 48 kHz;
    // a Series pad's sound interface (both ways in one); a 360 pad's headset interface (interrupt endpoints)
    struct AudioStream { u8 interface, alt, endpoint, channels; u16 size; } mic, speaker;
    struct IsoAudio *audio;  // the streams' memory, once they first ran
    bool audio_on;
    struct Headset *headset;  // a 360 pad's codec, while it runs
    u16 vendor, product;
    // no pad, but a bulk endpoint each way: for the class driver
    u8 klass, subclass, protocol, interface;
    u8 bulk_in, bulk_out;    // the endpoints' addresses
    u16 bulk_in_size, bulk_out_size;
    bool offered;
} Device;

#define ON_USB1(d) ((d)->root_port == FIFTH)

static Device devices[MAX_DEVICES];
static bool root_connected[ROOTS];
static u8 next_address = 1;

// --- pipes ------------------------------------------------------------------

static void pipe_init(Pipe *pipe, u32 flags)
{
    for (u32 i = 0; i < TDS_PER_ED; i++) pipe->td[i] = (Td){ 0 };
    pipe->dummy = 0;
    pipe->count = 0;
    pipe->ed.flags = flags;
    pipe->ed.tail = physical(&pipe->td[0]);
    pipe->ed.head = physical(&pipe->td[0]);
}

static bool pipe_idle(const Pipe *pipe) { return (pipe->ed.head & ~0xFu) == (pipe->ed.tail & ~0xFu); }
static bool pipe_halted(const Pipe *pipe) { return pipe->ed.head & 1; }

// Queues count TDs: tds[i] = { flags, buffer address or 0, length }.
typedef struct { u32 flags; const void *buffer; u32 length; } TdSpec;

static void pipe_queue(Pipe *pipe, const TdSpec *specs, u32 count)
{
    u32 index = pipe->dummy;
    pipe->first = index;
    pipe->count = count;
    for (u32 i = 0; i < count; i++) {
        u32 next = (index + 1) % TDS_PER_ED;
        Td *td = &pipe->td[index];
        td->flags = specs[i].flags | TD_NO_INTERRUPT | TD_NOT_ACCESSED;
        if (specs[i].length) {
            td->buffer = physical(specs[i].buffer);
            td->end = td->buffer + specs[i].length - 1;
        } else {
            td->buffer = td->end = 0;
        }
        td->next = physical(&pipe->td[next]);
        index = next;
    }
    pipe->td[index] = (Td){ 0 };
    pipe->dummy = index;
    pipe->ed.tail = physical(&pipe->td[index]);  // last: the controller may start at once
}

// After a halt: drop what is left and run again.
static void pipe_recover(Pipe *pipe)
{
    pipe->ed.head = pipe->ed.tail;
}

// Bytes moved by TD i of the last transfer (its buffer moved on to 0 when all were).
static u32 td_moved(const Pipe *pipe, u32 i, u32 length)
{
    const Td *td = &pipe->td[(pipe->first + i) % TDS_PER_ED];
    if (!length) return 0;
    if (td->buffer == 0) return length;
    u32 start = td->end - (length - 1);
    return td->buffer - start;
}

static u32 td_code(const Pipe *pipe, u32 i) { return pipe->td[(pipe->first + i) % TDS_PER_ED].flags >> 28; }

static void link_after(Pipe *anchor, Pipe *pipe)
{
    pipe->ed.next = anchor->ed.next;
    anchor->ed.next = physical(&pipe->ed);
}

static void unlink_from(Pipe *anchor, Pipe *pipe)
{
    pipe->ed.flags |= ED_SKIP;
    u32 target = physical(&pipe->ed);
    for (Pipe *p = anchor; ; ) {
        if (p->ed.next == target) {
            p->ed.next = pipe->ed.next;
            break;
        }
        if (!p->ed.next || p == &memory->iso_anchor) break;  // (past it: isochronous EDs, not in memory)
        p = (Pipe *)((u8 *)memory + (p->ed.next - memory_physical) - __builtin_offsetof(Pipe, ed));
    }
}

// There is something new on the list: the controller looks (it stops at an empty one).
#define CONTROL_FILLED 0x02
#define BULK_FILLED 0x04
static void list_filled(const Device *d, u32 list)
{
    if (ON_USB1(d)) REG1(HC_COMMAND) = list;
    else REG(HC_COMMAND) = list;
}

static void sleep_ms(u32 ms)
{
    LARGE_INTEGER t = { .QuadPart = -(LONGLONG)ms * 10000 };
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

// --- control transfers (the thread) -----------------------------------------

static u32 ed_flags(u32 address, u32 endpoint, u32 max_packet, bool low_speed)
{
    return address | endpoint << 7 | (low_speed ? ED_LOW_SPEED : 0) | max_packet << 16;
}

// The setup packet and its data have one buffer: one request at a time, from
// whichever thread (the class driver's, too).
static KEVENT control_free;
static void control_lock(void) { KeWaitForSingleObject(&control_free, Executive, KernelMode, FALSE, NULL); }
static void control_unlock(void) { KeSetEvent(&control_free, 0, FALSE); }

// Why the last request that failed did, for the log: its stage (1 setup, 2, 3), and the
// controller's code: 1, 2 garbled, 5 silence, 15 "not now" for half a second.
static u32 failed_stage, failed_code;

// Returns bytes moved in the data stage, or -1. With the lock.
static int control(Device *d, int index, u8 type, u8 request, u16 value, u16 windex, u16 length, void *data)
{
    Pipe *pipe = &memory->control[index];
    if (length > sizeof memory->control_data) return -1;
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    pipe->ed.flags = ed_flags(d->address, 0, d->max_packet0, d->low_speed);
    u8 *s = memory->setup;
    s[0] = type; s[1] = request; s[2] = (u8)value; s[3] = (u8)(value >> 8);
    s[4] = (u8)windex; s[5] = (u8)(windex >> 8); s[6] = (u8)length; s[7] = (u8)(length >> 8);
    bool in = type & 0x80;
    if (!in && length) for (u32 i = 0; i < length; i++) memory->control_data[i] = ((u8 *)data)[i];
    TdSpec specs[3];
    u32 count = 0;
    specs[count++] = (TdSpec){ TD_SETUP | TD_DATA0, memory->setup, 8 };
    if (length) specs[count++] = (TdSpec){ (in ? TD_IN | TD_ROUNDING : TD_OUT) | TD_DATA1, memory->control_data, length };
    specs[count++] = (TdSpec){ (in && length ? TD_OUT : TD_IN) | TD_DATA1, NULL, 0 };
    pipe_queue(pipe, specs, count);
    list_filled(d, CONTROL_FILLED);
    KfLowerIrql(irql);

    for (int waited = 0; waited < 500; waited++) {
        if (pipe_idle(pipe) || pipe_halted(pipe)) break;
        sleep_ms(1);
    }
    irql = KeRaiseIrqlToDpcLevel();
    int result = -1;
    if (pipe_idle(pipe) && !pipe_halted(pipe)) {
        result = length ? (int)td_moved(pipe, 1, length) : 0;
        if (in && length) for (int i = 0; i < result; i++) ((u8 *)data)[i] = memory->control_data[i];
        KfLowerIrql(irql);
        return result;
    }
    failed_stage = failed_code = 0;
    for (u32 i = 0; i < count && !failed_stage; i++)
        if (td_code(pipe, i)) failed_stage = i + 1, failed_code = td_code(pipe, i);
    if (pipe_halted(pipe)) {
        pipe_recover(pipe);  // halted: the controller has let go of it
        pipe->ed.head &= ~1u;
    } else {
        pipe->ed.flags |= ED_SKIP;  // still running (NAKs): take it back once the frame is over
        KfLowerIrql(irql);
        sleep_ms(2);
        irql = KeRaiseIrqlToDpcLevel();
        pipe_recover(pipe);
        pipe->ed.head &= ~1u;
        pipe->ed.flags &= ~ED_SKIP;
    }
    KfLowerIrql(irql);
    return result;
}

static int device_index(Device *d) { return (int)(d - devices); }

static int request(Device *d, u8 type, u8 req, u16 value, u16 index, u16 length, void *data)
{
    control_lock();
    int result = control(d, device_index(d), type, req, value, index, length, data);
    control_unlock();
    return result;
}

// --- bulk transfers, for a class driver (api.h version 6: usbdrive) -----------

#define HEAD_HALTED 1u
#define HEAD_TOGGLE 2u  // the next packet is DATA1

static struct Bulk {
    int id;            // 0: free
    Device *device;
    volatile bool running;
    KEVENT done;
} bulks[BULK_DEVICES];
static const USBPAD_CLASS *volatile class_driver;

static struct Bulk *bulk_of(int id)
{
    for (int i = 0; i < BULK_DEVICES; i++)
        if (id && bulks[i].id == id) return &bulks[i];
    return NULL;
}

static bool bulk_idle(const BulkPipe *p) { return (p->ed.head & ~0xFu) == p->ed.tail; }

static void bulk_pipe_init(BulkPipe *p, const Device *d, u32 flags)
{
    *p = (BulkPipe){ 0 };
    p->ed.flags = flags;
    p->ed.tail = p->ed.head = physical(&p->td[0]);
    link_after(&memory->bulk_anchor[ON_USB1(d)], (Pipe *)p);
}

// The pieces that go this pipe's way, as TDs behind the dummy; false: too long. The controller starts on them at once.
static bool bulk_queue(BulkPipe *p, const USBPAD_BULK *pieces, int count, bool in, u32 packet)
{
    u32 index = p->dummy, last = BULK_TDS;
    p->first = index;
    p->count = 0;
    for (int i = 0; i < count; i++) {
        if (pieces[i].in != in) continue;
        u32 at = (u32)MmGetPhysicalAddress(pieces[i].data), left = pieces[i].length;
        while (left) {
            u32 n = 8192 - (at & 4095);  // a TD reaches into two pages
            if (n < left) n -= n % packet;
            else n = left;
            if (p->count == BULK_TDS - 1) return false;
            u32 next = (index + 1) % BULK_TDS;
            p->td[index] = (Td){ (in ? TD_IN : TD_OUT) | TD_NO_INTERRUPT | TD_NOT_ACCESSED, at, physical(&p->td[next]), at + n - 1 };
            p->length[index] = (u16)n;
            p->count++;
            last = index;
            index = next;
            at += n;
            left -= n;
        }
    }
    if (last == BULK_TDS) return true;  // nothing this way
    // less than asked for is fine at the end only: anywhere else it would put what follows in the wrong place
    if (in) p->td[last].flags |= TD_ROUNDING;
    p->td[index] = (Td){ 0 };
    p->dummy = index;
    p->ed.tail = physical(&p->td[index]);
    return true;
}

// Takes back what the controller has not done. It keeps the toggle. Passive.
static void bulk_stop(BulkPipe *p)
{
    if (bulk_idle(p) && !(p->ed.head & HEAD_HALTED)) return;
    p->ed.flags |= ED_SKIP;
    sleep_ms(2);  // it may still be in it this frame
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    p->ed.head = p->ed.tail | (p->ed.head & HEAD_TOGGLE);
    p->ed.flags &= ~ED_SKIP;
    KfLowerIrql(irql);
}

// What became of each piece, and the first thing that went wrong.
static u32 bulk_count(const BulkPipe *p, USBPAD_BULK *pieces, int count, bool in)
{
    u32 t = 0, code = 0;
    for (int i = 0; i < count; i++) {
        if (pieces[i].in != in) continue;
        pieces[i].moved = 0;
        for (u32 left = pieces[i].length; left && t < p->count; t++) {
            u32 k = (p->first + t) % BULK_TDS, n = p->length[k], c = p->td[k].flags >> 28;
            left -= n;
            if (c >= 14) continue;  // not done
            pieces[i].moved += p->td[k].buffer ? n - (p->td[k].end + 1 - p->td[k].buffer) : n;
            if (c && !code) code = c;
        }
    }
    return code;
}

int host_usb_bulk(int id, USBPAD_BULK *pieces, int count, ULONG timeout_ms)
{
    for (int i = 0; i < count; i++) pieces[i].moved = 0;
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    struct Bulk *b = bulk_of(id);
    if (!b) {
        KfLowerIrql(irql);
        return USBPAD_USB_GONE;
    }
    int n = (int)(b - bulks);
    BulkPipe *in = &memory->bulk_in[n], *out = &memory->bulk_out[n];
    KeResetEvent(&b->done);
    if (!bulk_queue(in, pieces, count, true, b->device->bulk_in_size) || !bulk_queue(out, pieces, count, false, b->device->bulk_out_size)) {
        KfLowerIrql(irql);
        bulk_stop(in);
        return USBPAD_USB_ERROR;
    }
    b->running = true;  // host_poll looks for its end
    list_filled(b->device, BULK_FILLED);
    KfLowerIrql(irql);

    LARGE_INTEGER limit = { .QuadPart = -(LONGLONG)timeout_ms * 10000 };
    bool late = KeWaitForSingleObject(&b->done, Executive, KernelMode, FALSE, &limit) == STATUS_TIMEOUT;
    if (b->id != id) return USBPAD_USB_GONE;
    b->running = false;
    bulk_stop(in);
    bulk_stop(out);
    u32 code_out = bulk_count(out, pieces, count, false), code_in = bulk_count(in, pieces, count, true);
    static u8 told;
    if ((code_out | code_in | late) && (code_in != 9 || code_out) && told < 40)
        told++, note("drive on front port %u: transfer failed (out %u, in %u%s)", (ULONG)FRONT(b->device->root_port) + 1, (ULONG)code_out, (ULONG)code_in, (ULONG)(late ? ", too late" : ""));
    if (code_out == 4 || code_in == 4) return USBPAD_USB_STALL;
    if (code_out) return USBPAD_USB_ERROR;
    if (code_in) return code_in == 9 ? USBPAD_USB_SHORT : USBPAD_USB_ERROR;
    return late ? USBPAD_USB_TIMEOUT : USBPAD_USB_OK;
}

// From host_poll.
static void bulk_poll(void)
{
    for (int i = 0; i < BULK_DEVICES; i++) {
        struct Bulk *b = &bulks[i];
        if (!b->running) continue;
        const BulkPipe *in = &memory->bulk_in[i], *out = &memory->bulk_out[i];
        bool halted = (in->ed.head | out->ed.head) & HEAD_HALTED;
        if (!halted && !(bulk_idle(in) && bulk_idle(out))) continue;
        b->running = false;
        KeSetEvent(&b->done, 1, FALSE);
    }
}

int host_usb_control(int id, u8 type, u8 req, u16 value, u16 index, u16 length, void *data)
{
    control_lock();
    struct Bulk *b = bulk_of(id);  // remove_device takes the lock too: the device stays for this request
    int result = b ? control(b->device, device_index(b->device), type, req, value, index, length, data) : USBPAD_USB_GONE;
    if (b && result >= 0 && type == 0x02 && req == 1 && value == 0) {  // CLEAR_FEATURE(ENDPOINT_HALT): it starts at DATA0 again
        int n = (int)(b - bulks);
        BulkPipe *p = index & 0x80 ? &memory->bulk_in[n] : &memory->bulk_out[n];
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        if (bulk_idle(p)) p->ed.head &= ~HEAD_TOGGLE;
        KfLowerIrql(irql);
    }
    control_unlock();
    return result < 0 && result != USBPAD_USB_GONE ? USBPAD_USB_ERROR : result;
}

bool host_usb_class(const USBPAD_CLASS *driver)
{
    if (class_driver) return false;
    class_driver = driver;
    return true;
}

// Devices the class driver has not seen yet (it may come later than they), port 5's
// first: that one is built in, and usbdrive takes a single drive. From host_thread.
static void offer_devices(void)
{
    static int last_id;
    const USBPAD_CLASS *driver = class_driver;
    if (!driver) return;
    for (int i = 0; i < 2 * MAX_DEVICES; i++) {
        Device *d = &devices[i % MAX_DEVICES];
        if (!d->used || !d->bulk_in || !d->bulk_out || d->offered || ON_USB1(d) != (i < MAX_DEVICES)) continue;
        int n = 0;
        while (n < BULK_DEVICES && bulks[n].id) n++;
        if (n == BULK_DEVICES) return;
        d->offered = true;
        struct Bulk *b = &bulks[n];
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        bulk_pipe_init(&memory->bulk_in[n], d, ed_flags(d->address, d->bulk_in & 0xF, d->bulk_in_size, false) | 2u << 11);
        bulk_pipe_init(&memory->bulk_out[n], d, ed_flags(d->address, d->bulk_out & 0xF, d->bulk_out_size, false) | 1u << 11);
        KeInitializeEvent(&b->done, NotificationEvent, FALSE);
        b->running = false;
        b->device = d;
        b->id = ++last_id;
        KfLowerIrql(irql);
        USBPAD_USB usb = { b->id, d->vendor, d->product, d->klass, d->subclass, d->protocol, d->interface,
                            d->bulk_in, d->bulk_out, (u8)(FRONT(d->root_port) + 1) };
        if (driver->attach(&usb)) continue;
        irql = KeRaiseIrqlToDpcLevel();
        b->id = 0;
        unlink_from(&memory->bulk_anchor[ON_USB1(d)], (Pipe *)&memory->bulk_in[n]);
        unlink_from(&memory->bulk_anchor[ON_USB1(d)], (Pipe *)&memory->bulk_out[n]);
        KfLowerIrql(irql);
        sleep_ms(2);
    }
}

// remove_device's part: ends what runs. DISPATCH_LEVEL; returns the id, 0 if the class driver did not have it.
static int bulk_remove(Device *d)
{
    for (int i = 0; i < BULK_DEVICES; i++) {
        struct Bulk *b = &bulks[i];
        if (!b->id || b->device != d) continue;
        int id = b->id;
        unlink_from(&memory->bulk_anchor[ON_USB1(d)], (Pipe *)&memory->bulk_in[i]);
        unlink_from(&memory->bulk_anchor[ON_USB1(d)], (Pipe *)&memory->bulk_out[i]);
        b->id = 0;
        b->running = false;
        KeSetEvent(&b->done, 1, FALSE);
        return id;
    }
    return 0;
}

// --- pads -------------------------------------------------------------------

static void start_in(Device *d)
{
    int i = device_index(d);
    TdSpec spec = { TD_IN | TD_ROUNDING, memory->in_data[i], d->in_size };
    pipe_queue(&memory->in[i], &spec, 1);
}

static void start_pipes(Device *d)
{
    int i = device_index(d);
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    pipe_init(&memory->in[i], ed_flags(d->address, d->in_endpoint & 0xF, d->in_size, d->low_speed) | 2u << 11);
    link_after(&memory->interrupt_anchor, &memory->in[i]);
    if (d->out_endpoint) {
        pipe_init(&memory->out[i], ed_flags(d->address, d->out_endpoint & 0xF, d->out_size, d->low_speed) | 1u << 11);
        link_after(&memory->interrupt_anchor, &memory->out[i]);
    }
    d->in_queued = false;
    d->in_wait = 0;
    d->in_running = true;  // host_poll queues the reads
    KfLowerIrql(irql);
}

// --- sound: isochronous streams (a DualSense's or Series pad's microphone and output) ---

/* While player's Communicator is in (voicepad), a USB DualSense streams its
 * microphone (IN) and its output (OUT, 4 channels: headphones or speaker,
 * then the haptics) at 48 kHz, 16-bit. Each stream is an isochronous ED
 * behind iso_anchor with ISO_TDS TDs in a ring (one the dummy), each of
 * ISO_FRAMES packets of a frame each: ISO_FRAMES * (ISO_TDS - 1) ms queued.
 * host_poll takes the TDs the controller retired and queues new ones.
 * A Series pad's headset runs the same way once pads.c has agreed on the
 * formats with it; its samples come and go in GIP packets, one a frame. */
#define ISO_TDS 4
#define ISO_FRAMES 4
#define ISO_PACKET_MAX 392   // the DualSense's output: 4 channels * 2 bytes * 49 frames

typedef struct __attribute__((aligned(32))) {
    volatile u32 flags, bp0, next, be;
    volatile u16 psw[8];
} IsoTd;

typedef struct __attribute__((aligned(32))) {
    Ed ed;
    IsoTd td[ISO_TDS];
    u8 buffer[ISO_TDS][ISO_FRAMES * ISO_PACKET_MAX];  // a TD's buffer: 1568 bytes, so at most two pages
    u32 dummy, oldest, queued;
    u16 frame;      // the frame the next TD starts at
    u16 packet;     // bytes per packet
    volatile u32 good, bad, last_bad;  // packets done (for the log): fine, with an error, the last error code
} IsoPipe;

struct IsoAudio {
    IsoPipe mic, speaker;
    u32 physical;
};

static u32 iso_physical(const struct IsoAudio *a, const volatile void *p) { return a->physical + (u32)((const u8 *)p - (const u8 *)a); }
static u16 frame_number(void) { return (u16)memory->hcca[0][0x80 / 4]; }

static void iso_init(struct IsoAudio *a, IsoPipe *p, u32 flags, u16 packet)
{
    for (u32 i = 0; i < ISO_TDS; i++) p->td[i] = (IsoTd){ 0 };
    p->dummy = p->oldest = p->queued = 0;
    p->good = p->bad = p->last_bad = 0;
    p->packet = packet;
    p->ed.flags = flags | ED_ISO_FORMAT;
    p->ed.tail = p->ed.head = iso_physical(a, &p->td[0]);
    p->ed.next = 0;
}

// Queues one TD at p->frame (the dummy becomes it, the next slot the dummy). DISPATCH_LEVEL.
static void iso_queue(struct IsoAudio *a, IsoPipe *p, Device *d, bool out)
{
    u32 i = p->dummy, n = (i + 1) % ISO_TDS;
    IsoTd *td = &p->td[i];
    u8 *buffer = p->buffer[i];
    if (out && d->kind == PAD_GIP) {
        static short samples[ISO_FRAMES * 48 * 2];
        u32 channels = 1, hz = gip_format(d->state.hs_out, &channels), bytes = hz / 1000 * 2 * channels;
        for (u32 k = 0; k < ISO_FRAMES * bytes / 2; k++) samples[k] = 0;
        const USBPAD_VOICE *v = voice;
        u32 saved = mmio_interrupts_off();
        if (v) v->pad_speaker(d->player, samples, ISO_FRAMES * hz / 1000, channels, hz);
        mmio_interrupts_restore(saved);
        for (u32 k = 0; k < ISO_FRAMES; k++) {
            u8 *packet = buffer + k * p->packet;
            packet += gip_sound_header(&d->state, packet, bytes);
            for (u32 b = 0; b < bytes; b++) packet[b] = ((const u8 *)samples)[k * bytes + b];
        }
    } else if (out) {
        u32 frames = ISO_FRAMES * 48, channels = d->speaker.channels;
        for (u32 k = 0; k < ISO_FRAMES * p->packet; k++) buffer[k] = 0;
        const USBPAD_VOICE *v = voice;
        u32 saved = mmio_interrupts_off();
        if (v) v->pad_speaker(d->player, (short *)buffer, frames, channels, 48000);
        mmio_interrupts_restore(saved);
    }
    u32 start = iso_physical(a, buffer);
    td->bp0 = start & ~0xFFFu;
    td->be = start + ISO_FRAMES * p->packet - 1;
    for (u32 k = 0; k < 8; k++) {
        u32 at = start + (k < ISO_FRAMES ? k : 0) * p->packet;
        td->psw[k] = (u16)(0xE000 | ((at & ~0xFFFu) != td->bp0 ? 0x1000 : 0) | (at & 0xFFF));
    }
    td->next = iso_physical(a, &p->td[n]);
    p->td[n] = (IsoTd){ 0 };
    td->flags = p->frame | 7u << 21 | (ISO_FRAMES - 1u) << 24 | 15u << 28;
    p->frame = (u16)(p->frame + ISO_FRAMES);
    p->dummy = n;
    p->queued++;
    p->ed.tail = iso_physical(a, &p->td[n]);  // last: the controller may take it at once
}

// Retired TDs: the microphone's go to the provider. Then the ring is topped up. DISPATCH_LEVEL.
static void iso_service(struct IsoAudio *a, IsoPipe *p, Device *d, bool out)
{
    while (p->queued && p->td[p->oldest].flags >> 28 != 15) {
        IsoTd *td = &p->td[p->oldest];
        for (u32 k = 0; k < ISO_FRAMES; k++) {
            u32 code = td->psw[k] >> 12;
            if (code == 0 || code == 9) p->good++;
            else p->bad++, p->last_bad = code;
        }
        if (!out) {
            const USBPAD_VOICE *v = voice;
            u32 channels = d->mic.channels;
            for (u32 k = 0; k < ISO_FRAMES && v; k++) {
                u32 status = td->psw[k], code = status >> 12, size = status & 0x7FF;
                if ((code != 0 && code != 9) || !size) continue;  // 9: a short packet, as usual
                if (size > p->packet) size = p->packet;
                u32 saved = mmio_interrupts_off();
                const u8 *packet = p->buffer[p->oldest] + k * p->packet;
                if (d->kind == PAD_GIP) gip_sound_in(&d->state, d->player, packet, size, &pads[d->player]);
                else v->pad_mic(d->player, (const short *)packet, size / (2 * channels), channels, 48000);
                mmio_interrupts_restore(saved);
            }
        }
        p->oldest = (p->oldest + 1) % ISO_TDS;
        p->queued--;
    }
    // behind (the next TD's frame already here, or nothing queued): start again just ahead
    u16 now = frame_number();
    if (!p->queued || (short)(u16)(p->frame - now) < 1) p->frame = (u16)(now + 2);
    while (p->queued < ISO_TDS - 1) iso_queue(a, p, d, out);
}

static void iso_link(struct IsoAudio *a, IsoPipe *p)
{
    p->ed.next = memory->iso_anchor.ed.next;
    memory->iso_anchor.ed.next = iso_physical(a, &p->ed);
}

// Takes p out of the isochronous list (whoever points at it now points past it).
static void iso_unlink(struct IsoAudio *a, IsoPipe *p)
{
    u32 target = iso_physical(a, &p->ed);
    p->ed.flags |= ED_SKIP;
    if (memory->iso_anchor.ed.next == target) {
        memory->iso_anchor.ed.next = p->ed.next;
        return;
    }
    for (int i = 0; i < MAX_DEVICES; i++) {
        struct IsoAudio *b = devices[i].audio;
        if (!devices[i].used || !b || !devices[i].audio_on) continue;
        IsoPipe *q[2] = { &b->mic, &b->speaker };
        for (int k = 0; k < 2; k++)
            if (q[k]->ed.next == target) q[k]->ed.next = p->ed.next;
    }
}

// --- sound: a wired 360 pad's headset ----------------------------------------

/* Its own interface with interrupt endpoints (as xboxdrv found): 32-byte
 * packets of G.726, 4 bits a sample, low half first: the microphone at 16 kHz,
 * the output at 8 kHz. The pad sets the pace: it NAKs an output packet it has
 * no room for. Untested: no such headset here. */
#define HEADSET_PACKET 32

struct Headset {
    G726 decoder, encoder;
    bool reading;
    u32 in, out, bad;  // packets (for the log)
};

// From host_poll.
static void headset_service(Device *d)
{
    struct Headset *h = d->headset;
    int p = d->player;
    const USBPAD_VOICE *v = voice;
    short samples[2 * HEADSET_PACKET];
    Pipe *in = &memory->headset_in[p], *out = &memory->headset_out[p];
    if (d->mic.endpoint) {
        if (pipe_halted(in)) {
            pipe_recover(in);
            in->ed.head &= ~1u;
            h->reading = false;
            h->bad++;
        } else if (h->reading && pipe_idle(in)) {
            u32 n = td_code(in, 0) == 0 ? td_moved(in, 0, d->mic.size) : 0;
            for (u32 i = 0; i < n; i++) {
                u8 b = memory->headset_in_data[p][i];
                samples[2 * i] = g726_decode(&h->decoder, b & 0x0F);
                samples[2 * i + 1] = g726_decode(&h->decoder, b >> 4);
            }
            if (n) h->in++;
            u32 saved = mmio_interrupts_off();
            if (v && n) v->pad_mic(p, samples, 2 * n, 1, 16000);
            mmio_interrupts_restore(saved);
            h->reading = false;
        }
        if (!h->reading) {
            TdSpec spec = { TD_IN | TD_ROUNDING, memory->headset_in_data[p], d->mic.size };
            pipe_queue(in, &spec, 1);
            h->reading = true;
        }
    }
    if (d->speaker.endpoint && (pipe_idle(out) || pipe_halted(out))) {
        if (pipe_halted(out)) {
            pipe_recover(out);
            out->ed.head &= ~1u;
            h->bad++;
        }
        u32 bytes = d->speaker.size;
        for (u32 i = 0; i < 2 * bytes; i++) samples[i] = 0;
        u32 saved = mmio_interrupts_off();
        if (v) v->pad_speaker(p, samples, 2 * bytes, 1, 8000);
        mmio_interrupts_restore(saved);
        for (u32 i = 0; i < bytes; i++) {
            u8 low = g726_encode(&h->encoder, samples[2 * i]);
            memory->headset_out_data[p][i] = (u8)(low | g726_encode(&h->encoder, samples[2 * i + 1]) << 4);
        }
        TdSpec spec = { TD_OUT, memory->headset_out_data[p], bytes };
        pipe_queue(out, &spec, 1);
        h->out++;
    }
}

static void headset_unlink(Device *d)
{
    if (d->mic.endpoint) unlink_from(&memory->interrupt_anchor, &memory->headset_in[d->player]);
    if (d->speaker.endpoint) unlink_from(&memory->interrupt_anchor, &memory->headset_out[d->player]);
}

// Starts (on) or stops it. Passive.
static void headset_switch(Device *d, bool on)
{
    static struct Headset headsets[PLAYERS];
    int p = d->player;
    if (on) {
        struct Headset *h = &headsets[p];
        *h = (struct Headset){ 0 };
        g726_start(&h->decoder);
        g726_start(&h->encoder);
        // CLEAR_FEATURE(ENDPOINT_HALT): both sides start at DATA0
        if (d->mic.endpoint) request(d, 0x02, 1, 0, d->mic.endpoint, 0, NULL);
        if (d->speaker.endpoint) request(d, 0x02, 1, 0, d->speaker.endpoint, 0, NULL);
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        if (d->mic.endpoint) {
            pipe_init(&memory->headset_in[p], ed_flags(d->address, d->mic.endpoint & 0xF, d->mic.size, false) | 2u << 11);
            link_after(&memory->interrupt_anchor, &memory->headset_in[p]);
        }
        if (d->speaker.endpoint) {
            pipe_init(&memory->headset_out[p], ed_flags(d->address, d->speaker.endpoint & 0xF, d->speaker.size, false) | 1u << 11);
            link_after(&memory->interrupt_anchor, &memory->headset_out[p]);
        }
        d->headset = h;
        d->audio_on = true;  // host_poll runs it
        KfLowerIrql(irql);
    } else {
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        headset_unlink(d);
        d->audio_on = false;
        KfLowerIrql(irql);
        sleep_ms(2);  // the controller may still be in them this frame
    }
    note("player %u: 360 headset sound %s", (ULONG)FRONT(p) + 1, on ? "on" : "off");
}

/* Starts (on) or stops a pad's streams. Passive (control transfers). */
static void audio_switch(Device *d, bool on)
{
    if (on == d->audio_on) return;
    if (d->kind == PAD_X360) {
        headset_switch(d, on);
        return;
    }
    bool gip = d->kind == PAD_GIP;
    struct IsoAudio *a = d->audio;
    if (on) {
        if (!a) {
            a = MmAllocateContiguousMemoryEx(sizeof *a, 0, 0x03FFFFFF, 4096, PAGE_READWRITE | PAGE_NOCACHE);
            if (!a) {
                note("player %u: no memory for the pad's sound", (ULONG)FRONT(d->player) + 1);
                return;
            }
            a->physical = (u32)MmGetPhysicalAddress(a);
            d->audio = a;
        }
        static const u8 rate[3] = { 0x80, 0xBB, 0x00 };  // 48000
        if (gip) request(d, 0x01, 11, 0, d->mic.interface, 0, NULL);  // off first: some pads need it (xone)
        bool mic = d->mic.endpoint && request(d, 0x01, 11, d->mic.alt, d->mic.interface, 0, NULL) >= 0;
        bool speaker = d->speaker.endpoint && request(d, 0x01, 11, d->speaker.alt, d->speaker.interface, 0, NULL) >= 0;
        if (mic && !gip) request(d, 0x22, 1, 0x0100, d->mic.endpoint, 3, (void *)rate);  // SET_CUR sampling frequency (may stall)
        if (speaker && !gip) request(d, 0x22, 1, 0x0100, d->speaker.endpoint, 3, (void *)rate);
        u16 out_packet = (u16)(48 * 2 * d->speaker.channels);
        if (out_packet > d->speaker.size) out_packet = d->speaker.size;
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        iso_init(a, &a->mic, ed_flags(d->address, d->mic.endpoint & 0xF, d->mic.size, false) | 2u << 11 | (mic ? 0 : ED_SKIP), d->mic.size);
        iso_init(a, &a->speaker, ed_flags(d->address, d->speaker.endpoint & 0xF, d->speaker.size, false) | 1u << 11 | (speaker ? 0 : ED_SKIP),
                 out_packet);
        iso_link(a, &a->mic);
        iso_link(a, &a->speaker);
        d->state.hs_on = mic || speaker;
        d->audio_on = true;  // host_poll queues the TDs
        KfLowerIrql(irql);
        if (gip) note("player %u: headset sound on (interface %s)", (ULONG)FRONT(d->player) + 1, mic && speaker ? "set" : "refused");
        else note("player %u: pad sound on (microphone %u channels, output %u)", (ULONG)FRONT(d->player) + 1,
             (ULONG)(mic ? d->mic.channels : 0), (ULONG)(speaker ? d->speaker.channels : 0));
    } else {
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        iso_unlink(a, &a->mic);
        iso_unlink(a, &a->speaker);
        d->audio_on = false;
        d->state.hs_on = false;
        if (d->state.hs_step <= GIP_SOUND_READY) d->state.hs_step = 0;
        KfLowerIrql(irql);
        sleep_ms(2);  // the controller may still be in them this frame
        if (d->mic.endpoint) request(d, 0x01, 11, 0, d->mic.interface, 0, NULL);
        if (d->speaker.endpoint) request(d, 0x01, 11, 0, d->speaker.interface, 0, NULL);
        note("player %u: pad sound off", (ULONG)FRONT(d->player) + 1);
    }
}

/* What the configuration offers for sound: audio streaming interfaces
 * (class 1, subclass 2) with an alternate setting of 16-bit samples at 48 kHz
 * and an isochronous endpoint. */
static void find_audio(Device *d, const u8 *config, u32 total)
{
    u8 interface = 0, alt = 0, channels = 0;
    bool streaming = false, usable = false;
    for (u32 at = 0; at + 2 <= total && config[at] >= 2; at += config[at]) {
        const u8 *x = config + at;
        if (x[1] == 4 && x[0] >= 9) {
            interface = x[2], alt = x[3];
            streaming = x[5] == 1 && x[6] == 2;
            usable = false;
        } else if (x[1] == 0x24 && streaming && x[0] >= 8 && x[2] == 2 && x[3] == 1) {  // FORMAT_TYPE I
            channels = x[4];
            usable = x[5] == 2 && channels >= 1 && channels <= 4;
            bool rate = x[7] == 0;  // continuous
            for (u32 k = 0; k < x[7] && 8 + 3 * k + 2 < x[0]; k++)
                rate |= (x[8 + 3 * k] | x[9 + 3 * k] << 8 | x[10 + 3 * k] << 16) == 48000;
            usable &= rate;
        } else if (x[1] == 5 && streaming && usable && (x[3] & 3) == 1) {
            struct AudioStream *s = x[2] & 0x80 ? &d->mic : &d->speaker;
            u16 size = (x[4] | x[5] << 8) & 0x7FF;
            if (s->endpoint || size > ISO_PACKET_MAX || size < 48 * 2 * channels) continue;
            *s = (struct AudioStream){ interface, alt, x[2], channels, size };
        }
    }
}

/* A Series pad's sound interface (its second GIP interface, alternate setting
 * 1: isochronous both ways), or a 360 pad's headset interface (protocol 03,
 * its first endpoint each way). */
static void find_headset(Device *d, const u8 *config, u32 total)
{
    u8 interface = 0, alt = 0, type = 0;
    for (u32 at = 0; at + 2 <= total && config[at] >= 2; at += config[at]) {
        const u8 *x = config + at;
        if (x[1] == 4 && x[0] >= 9) {
            interface = x[2], alt = x[3], type = 0;
            if (x[5] != 0xFF) continue;
            if (d->kind == PAD_GIP && x[6] == 0x47 && x[7] == 0xD0 && alt == 1) type = 1;
            if (d->kind == PAD_X360 && x[6] == 0x5D && x[7] == 0x03 && alt == 0) type = 3;
        } else if (x[1] == 5 && x[0] >= 7 && type && (x[3] & 3) == type) {
            struct AudioStream *s = x[2] & 0x80 ? &d->mic : &d->speaker;
            u16 size = (x[4] | x[5] << 8) & 0x7FF;
            if (s->endpoint || !size || size > ISO_PACKET_MAX) continue;
            if (type == 3 && size > HEADSET_PACKET) size = HEADSET_PACKET;
            *s = (struct AudioStream){ interface, alt, x[2], 1, size };
        }
    }
    if (d->kind == PAD_GIP && (!d->mic.endpoint || !d->speaker.endpoint || d->mic.interface != d->speaker.interface))
        d->mic.endpoint = d->speaker.endpoint = 0;
}

// Every millisecond, from the timer DPC. A pad is read only once the title
// has connected its USB interrupt (nothing wants its reports earlier), and no
// more often than its endpoint asks: read every frame from the boot on, a
// Hunter (it answers every poll, where a Duke NAKs until something changes)
// left the hard disk unanswered and the title failed with error 08.
void host_poll(void)
{
    if (!memory) return;
    REG(HC_STATUS) = 0x02;  // WritebackDoneHead: let the done queue go on (the EDs say what is done)
    if (fifth) REG1(HC_STATUS) = 0x02;
    bulk_poll();
    bool title = vohci_title_interrupt != NULL;
    for (int i = 0; i < MAX_DEVICES; i++) {
        Device *d = &devices[i];
        if (!d->used || !d->in_running || d->player < 0) continue;
        Pipe *in = &memory->in[i];
        if (d->in_queued) {
            if (pipe_halted(in)) {
                pipe_recover(in);
                in->ed.head &= ~1u;
                d->in_queued = false;
                d->in_wait = d->in_interval;
            } else if (pipe_idle(in)) {
                u32 n = td_moved(in, 0, d->in_size);
                if (td_code(in, 0) == 0 && n) {
                    u32 saved = mmio_interrupts_off();
                    pad_input(d->kind, &d->state, memory->in_data[i], n, &pads[d->player]);
                    mmio_interrupts_restore(saved);
                }
                d->in_queued = false;
                d->in_wait = d->in_interval;
            }
        }
        if (!d->in_queued && title) {
            if (d->in_wait > 1) d->in_wait--;
            else {
                start_in(d);
                d->in_queued = true;
            }
        }
        Pipe *out = &memory->out[i];
        if (d->out_endpoint && (pipe_idle(out) || pipe_halted(out))) {
            if (pipe_halted(out)) {
                pipe_recover(out);
                out->ed.head &= ~1u;
            }
            u32 saved = mmio_interrupts_off();
            u32 serial = pads[d->player].rumble_serial;
            u32 n = serial != d->out_serial ? pad_output(d->kind, &d->state, &pads[d->player], memory->out_data[i]) : 0;
            d->out_serial = serial;
            if (!n) n = pad_pending_output(d->kind, &d->state, FRONT(d->player), &pads[d->player], mute_lights[d->player], memory->out_data[i]);
            mmio_interrupts_restore(saved);
            if (n) {
                TdSpec spec = { TD_OUT, memory->out_data[i], n };
                pipe_queue(out, &spec, 1);
            }
        }
        if (d->audio_on && d->kind == PAD_X360) {
            headset_service(d);
        } else if (d->audio_on && d->kind == PAD_GIP) {
            if (d->state.hs_step != GIP_SOUND_READY) continue;
            u32 channels = 1, bytes = gip_format(d->state.hs_out, &channels) / 1000 * 2;
            bytes *= channels;
            bytes += bytes < 0x80 ? 4 : 6;  // gip_sound_header
            if (!d->audio->speaker.queued) d->audio->speaker.packet = (u16)bytes;
            iso_service(d->audio, &d->audio->mic, d, false);
            if (bytes <= d->speaker.size) iso_service(d->audio, &d->audio->speaker, d, true);
        } else if (d->audio_on) {
            if (d->mic.endpoint) iso_service(d->audio, &d->audio->mic, d, false);
            if (d->speaker.endpoint) iso_service(d->audio, &d->audio->speaker, d, true);
        }
    }
}

bool log_counts;  // USBPAD_LOG

/* Each USB pad with sound streams it while its player has a Communicator
 * (voicepad) and stops when that goes. From host_thread. */
static void follow_communicators(void)
{
    static u32 logged_ms;
    u32 now_ms = (u32)(KeQueryInterruptTime() / 10000);
    bool log = log_counts && now_ms - logged_ms >= 10000;
    if (log) logged_ms = now_ms;
    for (int i = 0; i < MAX_DEVICES; i++) {
        Device *d = &devices[i];
        if (!d->used || d->player < 0 || (!d->mic.endpoint && !d->speaker.endpoint)) continue;
        audio_switch(d, voice && vohci_communicator_in(d->player));
        struct IsoAudio *a = d->audio;
        if (log && d->audio_on && d->headset)
            note("player %u: 360 headset: %u packets in, %u out, %u errors", (ULONG)FRONT(d->player) + 1, d->headset->in, d->headset->out, d->headset->bad);
        if (log && d->audio_on && a && d->kind == PAD_GIP)
            note("player %u: headset step %u, formats %x in %x out", (ULONG)FRONT(d->player) + 1, (ULONG)d->state.hs_step,
                 (ULONG)d->state.hs_in, (ULONG)d->state.hs_out);
        if (log && d->audio_on && a)
            note("player %u: pad sound: microphone %u packets, %u bad (last %u); output %u packets, %u bad (last %u)",
                 (ULONG)FRONT(d->player) + 1, a->mic.good, a->mic.bad, a->mic.last_bad,
                 a->speaker.good, a->speaker.bad, a->speaker.last_bad);
    }
}

// --- enumeration (the thread) -----------------------------------------------

static Device *new_device(void)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!devices[i].used) {
            devices[i] = (Device){ .used = true, .player = -1, .max_packet0 = 8 };
            return &devices[i];
        }
    }
    return NULL;
}

static void remove_device(Device *d)
{
    int i = device_index(d);
    control_lock();
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    int bulk = bulk_remove(d);
    if (d->in_running) {
        unlink_from(&memory->interrupt_anchor, &memory->in[i]);
        if (d->out_endpoint) unlink_from(&memory->interrupt_anchor, &memory->out[i]);
    }
    unlink_from(&memory->control_anchor[ON_USB1(d)], &memory->control[i]);
    if (d->audio_on && d->kind == PAD_X360) {
        headset_unlink(d);
        d->audio_on = false;
    } else if (d->audio_on) {
        iso_unlink(d->audio, &d->audio->mic);
        iso_unlink(d->audio, &d->audio->speaker);
        d->audio_on = false;
    }
    KfLowerIrql(irql);
    control_unlock();
    sleep_ms(2);  // the controller may still hold the EDs for this frame
    if (bulk) class_driver->detach(bulk);
    if (d->audio) {
        MmFreeContiguousMemory(d->audio);
        d->audio = NULL;
    }
    if (d->player >= 0) {
        note("player %u: %s gone", (ULONG)FRONT(d->player) + 1, pad_name(d->kind));
        pad_detach(d->player);
    }
    // whatever hung off it
    for (int k = 0; k < MAX_DEVICES; k++)
        if (devices[k].used && devices[k].hub == i + 1) remove_device(&devices[k]);
    d->used = false;
}

static bool player_taken(int player)
{
    for (int i = 0; i < MAX_DEVICES; i++)
        if (devices[i].used && devices[i].player == player) return true;
    return btpad_owns(player);  // a Bluetooth pad came first
}

const char *host_pad_type(int player)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        const Device *d = &devices[i];
        if (!d->used || d->player != player) continue;
        if (d->kind != PAD_XID) return pad_name(d->kind);
        if (d->vendor != 0x045E) return "Xbox controller";  // other makers' (the OG Hunter is ffff:ffff)
        return d->product == 0x0202 ? "Xbox Duke" : "Xbox Controller S";  // 0285, 0287, 0288, 0289
    }
    return NULL;
}

bool host_pad_light(int player)
{
    for (int i = 0; i < MAX_DEVICES; i++)
        if (devices[i].used && devices[i].player == player) return devices[i].kind == PAD_DS5;
    return false;
}

// Reads the configuration and decides what the device is. Returns its kind.
static int configure(Device *d, const u8 *device)
{
    u8 config[512];
    if (request(d, 0x80, 6, 0x0200, 0, 9, config) != 9) return PAD_NONE;
    u32 total = config[2] | config[3] << 8;
    if (total > sizeof config) total = sizeof config;
    if (request(d, 0x80, 6, 0x0200, 0, (u16)total, config) != (int)total) return PAD_NONE;
    u16 vendor = device[8] | device[9] << 8, product = device[10] | device[11] << 8;
    // The interface to use: the first one pads.c knows, else the first one
    // (a hub, or not a pad). A DualSense has three audio interfaces before
    // its HID one.
    u8 klass = 0, subclass = 0, protocol = 0, interface = 0xFF;
    for (u32 at = 0; at + 2 <= total && config[at] >= 2; at += config[at]) {
        const u8 *x = config + at;
        if (x[1] != 4 || x[3] != 0) continue;  // interfaces, alternate setting 0
        if (interface == 0xFF) interface = x[2], klass = x[5], subclass = x[6], protocol = x[7];
        if (pad_kind(vendor, product, x[5], x[6], x[7]) != PAD_NONE) {
            interface = x[2], klass = x[5], subclass = x[6], protocol = x[7];
            break;
        }
    }
    d->klass = klass, d->subclass = subclass, d->protocol = protocol, d->interface = interface;
    // and its interrupt endpoints, and the bulk ones
    bool inside = false;
    for (u32 at = 0; at + 2 <= total && config[at] >= 2; at += config[at]) {
        const u8 *x = config + at;
        if (x[1] == 4) {
            inside = x[2] == interface && x[3] == 0;
        } else if (x[1] == 5 && inside && (x[3] & 3) == 3) {
            u16 size = x[4] | x[5] << 8;
            if (size > 64) size = 64;
            if (x[2] & 0x80) {
                if (!d->in_endpoint) d->in_endpoint = x[2], d->in_size = (u8)size, d->in_interval = x[6] ? x[6] : 1;
            } else if (!d->out_endpoint) {
                d->out_endpoint = x[2], d->out_size = (u8)size;
            }
        } else if (x[1] == 5 && inside && (x[3] & 3) == 2) {
            u16 size = x[4] | x[5] << 8;
            if (size != 8 && size != 16 && size != 32 && size != 64) continue;
            if (x[2] & 0x80) {
                if (!d->bulk_in) d->bulk_in = x[2], d->bulk_in_size = size;
            } else if (!d->bulk_out) {
                d->bulk_out = x[2], d->bulk_out_size = size;
            }
        }
    }
    if (request(d, 0x00, 9, config[5], 0, 0, NULL) < 0) return PAD_NONE;  // SET_CONFIGURATION
    if (device[4] == 9 || klass == 9) return PAD_HUB;
    int kind = pad_kind(vendor, product, klass, subclass, protocol);
    if (kind != PAD_NONE || d->low_speed) d->bulk_in = d->bulk_out = 0;
    note("device %04x:%04x on front port %u hub %u.%u, class %02x/%02x/%02x: %s", (ULONG)vendor, (ULONG)product,
         (ULONG)FRONT(d->root_port) + 1, (ULONG)d->hub, (ULONG)d->hub_port, (ULONG)klass,
         (ULONG)subclass, (ULONG)protocol, pad_name(kind));
    if (kind == PAD_HID) request(d, 0x21, 0x0A, 0, interface, 0, NULL);  // SET_IDLE 0: report only changes
    d->kind = kind;
    if (kind == PAD_DS5) find_audio(d, config, total);
    if (kind == PAD_GIP || kind == PAD_X360) find_headset(d, config, total);
    if (kind == PAD_GIP && d->mic.endpoint) request(d, 0x01, 11, 0, d->mic.interface, 0, NULL);  // sound off until it is wanted, as xpad
    if (kind == PAD_XID) {
        // What the console's XID driver asks first. Pads that speak more than
        // XID (the Hunter, ffff:ffff) seem to take its absence for another
        // host: it dropped off and came back every ~10 s without it.
        u8 xid[20];
        int n = request(d, 0xC1, 6, 0x4200, interface, 16, xid);
        int in = request(d, 0xC1, 1, 0x0100, interface, 20, xid);
        int out = request(d, 0xC1, 1, 0x0200, interface, 6, xid);
        note("XID descriptor %u bytes, capabilities in %u out %u (65535: failed)", (ULONG)(u16)n, (ULONG)(u16)in, (ULONG)(u16)out);
    }
    return kind;
}

static void enumerate_hub(Device *hub);

// A device was reset on a port and answers at address 0.
static void attach(u8 root_port, int hub, u8 hub_port, bool low_speed)
{
    Device *d = new_device();
    if (!d) return;
    d->root_port = root_port;
    d->hub = (u8)hub;
    d->hub_port = hub_port;
    d->low_speed = low_speed;
    int i = device_index(d);
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    pipe_init(&memory->control[i], ed_flags(0, 0, 8, low_speed));
    link_after(&memory->control_anchor[ON_USB1(d)], &memory->control[i]);
    KfLowerIrql(irql);

    u8 device[18];
    if (request(d, 0x80, 6, 0x0100, 0, 8, device) != 8) {
        if (!quiet) note("front port %u: no answer (stage %u, code %u, %s speed)", (ULONG)FRONT(root_port) + 1, (ULONG)failed_stage,
                         (ULONG)failed_code, (ULONG)(low_speed ? "low" : "full"));
        remove_device(d);
        return;
    }
    d->max_packet0 = device[7] ? device[7] : 8;
    u8 address = next_address;
    next_address = next_address >= 127 ? 1 : next_address + 1;
    if (request(d, 0x00, 5, address, 0, 0, NULL) < 0) {
        remove_device(d);
        return;
    }
    d->address = address;
    sleep_ms(10);
    if (request(d, 0x80, 6, 0x0100, 0, 18, device) != 18) {
        remove_device(d);
        return;
    }
    d->vendor = device[8] | device[9] << 8, d->product = device[10] | device[11] << 8;
    d->kind = configure(d, device);
    if (d->kind == PAD_HUB) {
        enumerate_hub(d);
        return;
    }
    if (d->kind == PAD_NONE || !d->in_endpoint || ON_USB1(d)) return;  // kept, so it is not enumerated again
    int player = root_port;
    if (btpad_owns(player)) btpad_yield(player);
    if (player_taken(player)) return;
    d->player = player;
    u32 saved = mmio_interrupts_off();
    pad_start(d->kind, &d->state, &pads[player]);
    d->state.sound = d->mic.endpoint || d->speaker.endpoint;
    // (the others have sound only while a headset is in: pads.c)
    if (d->kind == PAD_DS5 && d->state.sound) pads[player].audio = PADAUDIO_USB;
    mmio_interrupts_restore(saved);
    start_pipes(d);
    note("player %u: %s", (ULONG)FRONT(player) + 1, pad_name(d->kind));
    pad_attach(player);
}

// --- hubs ---------------------------------------------------------------------

static void enumerate_hub(Device *hub)
{
    u8 descriptor[9];
    if (request(hub, 0xA0, 6, 0x2900, 0, sizeof descriptor, descriptor) < 3) return;
    hub->ports = descriptor[2] > 15 ? 15 : descriptor[2];
    for (u8 p = 1; p <= hub->ports; p++) request(hub, 0x23, 3, 8, p, 0, NULL);  // PORT_POWER
    sleep_ms(descriptor[5] * 2 + 20);
    note("hub on front port %u hub %u.%u: %u ports", (ULONG)FRONT(hub->root_port) + 1, (ULONG)hub->hub, (ULONG)hub->hub_port,
         (ULONG)hub->ports);
}

static void check_hub(Device *hub)
{
    int index = device_index(hub) + 1;
    for (u8 p = 1; p <= hub->ports; p++) {
        u8 status[4];
        if (request(hub, 0xA3, 0, 0, p, 4, status) != 4) return;
        u16 port_status = status[0] | status[1] << 8, change = status[2] | status[3] << 8;
        if (!(change & 1)) continue;
        request(hub, 0x23, 1, 16, p, 0, NULL);  // clear C_PORT_CONNECTION
        // whatever was there is gone
        for (int k = 0; k < MAX_DEVICES; k++)
            if (devices[k].used && devices[k].hub == index && devices[k].hub_port == p) remove_device(&devices[k]);
        if (!(port_status & 1)) continue;
        sleep_ms(100);
        request(hub, 0x23, 3, 4, p, 0, NULL);  // PORT_RESET
        bool reset = false;
        for (int t = 0; t < 50 && !reset; t++) {
            sleep_ms(2);
            if (request(hub, 0xA3, 0, 0, p, 4, status) == 4 && (status[2] & 0x10)) reset = true;
        }
        request(hub, 0x23, 1, 20, p, 0, NULL);  // clear C_PORT_RESET
        // some hubs flag the connection (and enable) again across the reset:
        // left set, the next round would take it for a new device
        request(hub, 0x23, 1, 16, p, 0, NULL);  // clear C_PORT_CONNECTION
        request(hub, 0x23, 1, 17, p, 0, NULL);  // clear C_PORT_ENABLE
        if (!reset || !(status[0] & 2)) continue;
        sleep_ms(10);
        attach(hub->root_port, index, p, status[1] & 2);
    }
}

// --- root ports -------------------------------------------------------------

/* A root port's reset is 10 ms long, and USB wants 50 from a host: several, with no gap
 * to speak of. */
#define LONG_RESET_MS 50
static void reset_root(u8 port, bool longer)
{
    u32 start = KeTickCount;
    do {
        ROOT_PORT(port) = PORT_PRS;
        if (longer) {
            sleep_ms(8);
            for (int t = 0; t < 400 && !(ROOT_PORT(port) & PORT_PRSC); t++) KeStallExecutionProcessor(20);
        }
        for (int t = 0; t < 50 && !(ROOT_PORT(port) & PORT_PRSC); t++) sleep_ms(2);
        ROOT_PORT(port) = PORT_PRSC;
    } while (longer && (ROOT_PORT(port) & PORT_CCS) && KeTickCount - start < LONG_RESET_MS);
}

#define RETRIES 10
#define SLOW_RETRY_MS 3000

static void check_root(u8 port)
{
    if (port == FIFTH && !fifth) return;
    static u8 retries[ROOTS];
    static u32 slow_from;
    u32 status = ROOT_PORT(port);
    if (!(status & PORT_CCS)) retries[port] = 0;  // unplugged
    // A hard disk that has given up may answer later: it keeps its power over a restart,
    // so nothing else brings it back. Only on port 5: a try holds up the other ports.
    quiet = port == FIFTH && retries[port] == RETRIES;
    if (quiet && KeTickCount - slow_from >= SLOW_RETRY_MS) root_connected[port] = false;
    if (!(status & PORT_CSC) && !!(status & PORT_CCS) == root_connected[port]) return;
    ROOT_PORT(port) = PORT_CSC;
    for (int k = 0; k < MAX_DEVICES; k++)
        if (devices[k].used && devices[k].hub == 0 && devices[k].root_port == port) remove_device(&devices[k]);
    root_connected[port] = status & PORT_CCS;
    if (!root_connected[port]) return;
    sleep_ms(100);
    reset_root(port, port == FIFTH || retries[port]);  // the pads always had the short one
    status = ROOT_PORT(port);
    if (status & PORT_PES) {
        sleep_ms(10);
        attach(port, 0, 0, status & PORT_LSDA);
    } else if (!quiet) {
        note("front port %u: the reset did not open it (%x)", (ULONG)FRONT(port) + 1, (ULONG)status);
    }
    /* Nothing came of it: try again in the next round, a few times. A pad
     * still waking up (a Series pad after the bus sat idle through a title's
     * load) does not answer at first, and would stay dead until replugged. */
    bool attached = false;
    for (int k = 0; k < MAX_DEVICES; k++)
        attached |= devices[k].used && devices[k].hub == 0 && devices[k].root_port == port;
    if (attached) retries[port] = 0;
    else if (retries[port] < RETRIES) {
        retries[port]++;
        root_connected[port] = false;
        note("front port %u: retry %u", (ULONG)FRONT(port) + 1, (ULONG)retries[port]);
    }
    if (port == FIFTH) slow_from = KeTickCount;
}

// USBPAD_LOG: every 10 s while anything moves: what the title did with the model, and
// each player's report.
static void note_status(void)
{
    static u32 last[8];
    bool changed = false;
    for (int i = 0; i < 8; i++) changed |= vohci_stats[i] != last[i];
    if (!changed) return;
    for (int i = 0; i < 8; i++) last[i] = vohci_stats[i];
    note("title: %u register accesses (%u not decoded), %u frames, %u TDs, %u interrupts, %u stalls, %u by a waiting read, %u to catch up",
         (ULONG)vohci_stats[0], (ULONG)vohci_stats[5], (ULONG)vohci_stats[1], (ULONG)vohci_stats[2],
         (ULONG)vohci_stats[3], (ULONG)vohci_stats[4], (ULONG)vohci_stats[6], (ULONG)vohci_stats[7]);
    for (int p = 0; p < PLAYERS; p++) {
        if (!pads[p].present) continue;
        const u8 *r = pads[p].report;
        note("player %u: report %u: %02x %02x %02x%02x%02x%02x%02x%02x%02x%02x %04x %04x %04x %04x, rumble %u", (ULONG)FRONT(p) + 1,
             (ULONG)pads[p].report_serial, (ULONG)r[2], (ULONG)r[3], (ULONG)r[4], (ULONG)r[5], (ULONG)r[6], (ULONG)r[7],
             (ULONG)r[8], (ULONG)r[9], (ULONG)r[10], (ULONG)r[11], (ULONG)(r[12] | r[13] << 8), (ULONG)(r[14] | r[15] << 8),
             (ULONG)(r[16] | r[17] << 8), (ULONG)(r[18] | r[19] << 8), (ULONG)pads[p].rumble_serial);
    }
}

/* A Series pad that stays silent after power-on is off (the bus was quiet
 * when it got power): suspend its root port and resume it, which a PC
 * waking up does, then pads.c sends power-on again. */
static void wake_gip_pads(void)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        Device *d = &devices[i];
        if (!d->used || d->kind != PAD_GIP || d->player < 0 || d->state.gip_wake != 1) continue;
        if (d->hub == 0) {
            u8 p = d->root_port;
            REG(HC_PORT(p)) = PORT_PSS;
            sleep_ms(100);  // 20 ms: only the second try woke it
            REG(HC_PORT(p)) = PORT_POCI;
            for (int t = 0; t < 30 && !(REG(HC_PORT(p)) & PORT_PSSC); t++) sleep_ms(2);
            REG(HC_PORT(p)) = PORT_PSSC;
            sleep_ms(10);
            note("front port %u: Series pad silent, port suspended and resumed (%u)", (ULONG)FRONT(p) + 1,
                 (ULONG)d->state.gip_wakes);
        }
        u32 saved = mmio_interrupts_off();
        d->state.gip_wake = 0x80;
        d->state.gip_wait = 1000;  // power-on right away
        mmio_interrupts_restore(saved);
    }
}

/* No title seen so far touches USB1. One that starts it with its own driver
 * gets it: ours has lost its lists then. */
static void fifth_watch(void)
{
    if (!fifth || REG1(HC_HCCA) == physical(memory->hcca[1])) return;
    fifth = false;
    note("the title runs USB1 itself: port 5 is off");
    for (int i = 0; i < MAX_DEVICES; i++)
        if (devices[i].used && devices[i].hub == 0 && ON_USB1(&devices[i])) remove_device(&devices[i]);
}

static volatile bool settled;
bool host_settled(void) { return settled; }
bool host_plugged(int player) { return REG(HC_PORT(player)) & PORT_CCS; }

// For a class driver: the bus before the title starts it (host_thread).
static volatile bool early, bus_seen;
static volatile u8 drive_ports = ALL_ROOTS;  // by root port

bool host_usb_start(void)
{
    early = true;
    return bus_seen;
}

VOID NTAPI host_thread(PVOID context)
{
    (void)context;
    // The bus is left alone until the title connects its USB interrupt, when
    // its own driver would start too: a Hunter (ffff:ffff) set up while the
    // XBE was still loading dropped off its port, the hard disk stopped
    // answering with it, and the title failed with error 08.
    // Unless a drive is wanted before that (an XBE starting from it): then
    // its port alone, if it had one in the last title, else all of them.
    while (!vohci_title_interrupt && !early) sleep_ms(20);
    if (!vohci_title_interrupt) {
        note("bus started early for a drive, ports %x", (ULONG)drive_ports);
        while (!vohci_title_interrupt) {
            for (u8 p = 0; p < ROOTS; p++)
                if (drive_ports >> p & 1) check_root(p);
            for (int i = 0; i < MAX_DEVICES; i++)
                if (devices[i].used && devices[i].kind == PAD_HUB) check_hub(&devices[i]);
            offer_devices();
            if (drive_ports == ALL_ROOTS || bulks[0].id) bus_seen = true;
            else drive_ports = ALL_ROOTS;  // it is not where it was
            sleep_ms(20);
        }
    }
    note("title started USB: looking for pads");
    for (u32 round = 0;; round++) {
        fifth_watch();
        for (u8 p = 0; p < ROOTS; p++) check_root(p);
        for (int i = 0; i < MAX_DEVICES; i++)
            if (devices[i].used && devices[i].kind == PAD_HUB) check_hub(&devices[i]);
        settled = true;  // the Bluetooth pads may take what is left
        offer_devices();
        bus_seen = true;
        if (log_counts && round % 200 == 199) note_status();
        btpad_note();
        tab_save();
        if (pad_addon()) pad_addon()->idle();
        gip_note();
        wake_gip_pads();
        follow_communicators();
        static bool guide[PLAYERS];
        for (int p = 0; p < PLAYERS; p++)
            if (pads[p].guide != guide[p]) {
                guide[p] = pads[p].guide;
                note("player %u: Guide %s", (ULONG)FRONT(p) + 1, guide[p] ? "down" : "up");
            }
        sleep_ms(50);
    }
}

// --- the controller ---------------------------------------------------------

/* Across a title switch the bus is kept running (frames go out, nothing
 * else): a Series pad turns itself off once the bus goes quiet for the
 * reboot, and only its Xbox button brings it back. host_stop leaves the
 * controller operational on an empty HCCA in a page kept over the reboot
 * (MmPersistContiguousMemory); host_start takes over from it without a
 * reset and frees it. */
#define KEEP_MAGIC 0x6B656570u  // 'keep', at word 64 of the kept page (past the HCCA's own 0x80..0x87)
#define KEEP_DRIVES 65          // word: the root ports with a drive (host_thread looks there first)
#define KEEP_ADDRESS 66         // word: the next device address: the devices not reset yet still have their old ones

static u32 *kept_page(void)
{
    if ((REG(HC_CONTROL) & 0xC0) != 0x80) return NULL;  // not operational
    u32 hcca = REG(HC_HCCA);
    if (!hcca || hcca >= 0x08000000u || (hcca & 0xFFF)) return NULL;
    u32 *page = (u32 *)(0x80000000u | hcca);
    // A title without usbpad leaves its own HCCA here, whose page may be gone.
    return MmIsAddressValid(page) && page[64] == KEEP_MAGIC ? page : NULL;
}

/* USB1 with the fifth port. The board ties its over-current pins to ground,
 * so it does nothing unless that check is off (HC_RH_A, as on USB0). It is
 * started from its reset every time: no pad needs its bus kept running. */
static bool fifth_start(void)
{
    if ((REG1(0) & 0xFF) != 0x10) return false;  // HcRevision
    REG1(HC_DISABLE) = 0xFFFFFFFFu;
    REG1(HC_COMMAND) = 0x01;  // HostControllerReset
    for (int t = 0; t < 100 && (REG1(HC_COMMAND) & 1); t++) KeStallExecutionProcessor(10);
    if (REG1(HC_COMMAND) & 1) return false;
    pipe_init(&memory->control_anchor[1], ED_SKIP);
    pipe_init(&memory->bulk_anchor[1], ED_SKIP);
    REG1(HC_HCCA) = physical(memory->hcca[1]);
    REG1(HC_CONTROL_HEAD) = physical(&memory->control_anchor[1].ed);
    REG1(HC_CONTROL_CURRENT) = 0;
    REG1(HC_BULK_HEAD) = physical(&memory->bulk_anchor[1].ed);
    REG1(HC_BULK_CURRENT) = 0;
    REG1(HC_FM_INTERVAL) = 0x2EDF | 0x2778u << 16 | 0x80000000u;
    REG1(HC_PERIODIC_START) = 0x2A2F;
    REG1(HC_STATUS) = 0xFFFFFFFFu;
    REG1(HC_CONTROL) = 0x80 | 0x20 | 0x10 | 3;  // operational, bulk and control lists, 4:1
    REG1(HC_RH_A) = 0x1200;
    REG1(HC_RH_B) = 0;
    REG1(HC_RH_STATUS) = 0x10000;
    ROOT_PORT(FIFTH) = 0x100;  // port power
    return true;
}

int host_start(void)
{
    memory = MmAllocateContiguousMemoryEx(sizeof(Memory), 0, 0x03FFFFFF, 4096, PAGE_READWRITE | PAGE_NOCACHE);
    if (!memory) return 1;
    for (u32 i = 0; i < sizeof(Memory) / 4; i++) ((u32 *)memory)[i] = 0;
    memory_physical = (u32)MmGetPhysicalAddress(memory);

    REG(HC_DISABLE) = 0xFFFFFFFFu;
    u32 *kept = kept_page();
    if (!kept) {
        REG(HC_COMMAND) = 0x01;  // HostControllerReset
        for (int t = 0; t < 100 && (REG(HC_COMMAND) & 1); t++) KeStallExecutionProcessor(10);
        if (REG(HC_COMMAND) & 1) return 2;
    }

    KeInitializeEvent(&control_free, SynchronizationEvent, TRUE);
    pipe_init(&memory->control_anchor[0], ED_SKIP);
    pipe_init(&memory->bulk_anchor[0], ED_SKIP);
    pipe_init(&memory->interrupt_anchor, ED_SKIP);
    pipe_init(&memory->iso_anchor, ED_SKIP | ED_ISO_FORMAT);
    memory->interrupt_anchor.ed.next = physical(&memory->iso_anchor.ed);
    for (int i = 0; i < 32; i++) memory->hcca[0][i] = physical(&memory->interrupt_anchor.ed);

    REG(HC_HCCA) = physical(memory->hcca[0]);
    REG(HC_CONTROL_HEAD) = physical(&memory->control_anchor[0].ed);
    REG(HC_CONTROL_CURRENT) = 0;
    REG(HC_BULK_HEAD) = physical(&memory->bulk_anchor[0].ed);
    REG(HC_BULK_CURRENT) = 0;
    REG(HC_FM_INTERVAL) = 0x2EDF | 0x2778u << 16 | 0x80000000u;
    REG(HC_PERIODIC_START) = 0x2A2F;
    REG(HC_STATUS) = 0xFFFFFFFFu;
    REG(HC_CONTROL) = 0x80 | 0x20 | 0x10 | 0x08 | 0x04 | 3;  // operational, bulk, control, isochronous and periodic lists, 4:1
    REG(HC_RH_A) = 0x1200;                      // no power switching, no over-current (as the XDK)
    REG(HC_RH_B) = 0;
    REG(HC_RH_STATUS) = 0x10000;               // power on
    for (int p = 0; p < PLAYERS; p++) {
        root_connected[p] = false;
        REG(HC_PORT(p)) = 0x100;  // port power
    }
    if (kept) {
        KeStallExecutionProcessor(2000);  // the controller has moved to the new HCCA
        if (kept[KEEP_DRIVES] & ALL_ROOTS) drive_ports = kept[KEEP_DRIVES] & ALL_ROOTS;
        if (kept[KEEP_ADDRESS] >= 1 && kept[KEEP_ADDRESS] <= 127) next_address = (u8)kept[KEEP_ADDRESS];
        kept[64] = 0;
        MmPersistContiguousMemory(kept, 4096, FALSE);
        MmFreeContiguousMemory(kept);
        note("bus kept running over the title switch");
    }
    fifth = fifth_start();
    if (!fifth) note("USB1 did not start: no port 5");
    return 0;
}

void host_stop(void)
{
    if (!memory) return;
    if (fifth) {
        REG1(HC_CONTROL) = 0;  // reset state
        REG1(HC_COMMAND) = 0x01;
    }
    REG(HC_DISABLE) = 0xFFFFFFFFu;
    u32 *page = MmAllocateContiguousMemoryEx(4096, 0, 0x03FFFFFF, 4096, PAGE_READWRITE | PAGE_NOCACHE);
    if (page) {
        for (int i = 0; i < 1024; i++) page[i] = 0;
        page[64] = KEEP_MAGIC;
        for (int i = 0; i < BULK_DEVICES; i++)
            if (bulks[i].id) page[KEEP_DRIVES] |= 1u << bulks[i].device->root_port;
        page[KEEP_ADDRESS] = next_address;
        MmPersistContiguousMemory(page, 4096, TRUE);
        REG(HC_CONTROL) = 0x80 | 3;  // operational, no lists: frames only
        KeStallExecutionProcessor(2000);  // the frame under way has left our lists
        REG(HC_CONTROL_HEAD) = 0;
        REG(HC_CONTROL_CURRENT) = 0;
        REG(HC_BULK_HEAD) = 0;
        REG(HC_BULK_CURRENT) = 0;
        REG(HC_HCCA) = (u32)MmGetPhysicalAddress(page);
        return;
    }
    REG(HC_CONTROL) = 0;     // reset state: the next title's driver starts from scratch
    REG(HC_COMMAND) = 0x01;
}
