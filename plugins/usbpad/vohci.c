// The USB controller the title sees: a model of USB0 (OHCI 1.0) with an
// original Xbox gamepad on each player port that has a pad (pads[]).
//
// The title's OHCD writes the registers (each access faults and lands in
// vohci_fault) and builds its schedule in memory exactly as for the real
// chip: the HCCA, endpoint descriptors (ED) and transfer descriptors (TD), by
// physical address. For each millisecond vohci_frame runs a frame over that
// schedule: TDs for our gamepads are answered here, retired onto the done
// queue, and the title's interrupt is raised the way the chip would raise it.
// A Communicator (the headset) can be in each Duke's top slot for voicepad:
// its isochronous EDs carry the voice both ways (run_iso_ed).
//
// Title memory is reached through windows (mmiotrap.h): it is ordinary
// memory, not mapped at 0x80000000 | physical. All of this with interrupts
// off.
#include "usbpad.h"

// Registers
#define R_REVISION 0x00
#define R_CONTROL 0x04
#define R_COMMAND 0x08
#define R_STATUS 0x0C
#define R_ENABLE 0x10
#define R_DISABLE 0x14
#define R_HCCA 0x18
#define R_PERIOD_CURRENT 0x1C
#define R_CONTROL_HEAD 0x20
#define R_CONTROL_CURRENT 0x24
#define R_BULK_HEAD 0x28
#define R_BULK_CURRENT 0x2C
#define R_DONE_HEAD 0x30
#define R_FM_INTERVAL 0x34
#define R_FM_REMAINING 0x38
#define R_FM_NUMBER 0x3C
#define R_PERIODIC_START 0x40
#define R_LS_THRESHOLD 0x44
#define R_RH_A 0x48
#define R_RH_B 0x4C
#define R_RH_STATUS 0x50
#define R_PORT 0x54
#define R_END (R_PORT + 4 * PLAYERS)

// HcControl
#define CONTROL_PLE 0x04
#define CONTROL_IE 0x08
#define CONTROL_CLE 0x10
#define CONTROL_BLE 0x20
#define CONTROL_HCFS 0xC0
#define HCFS_OPERATIONAL 0x80
// HcCommandStatus
#define COMMAND_HCR 0x01
#define COMMAND_CLF 0x02
#define COMMAND_BLF 0x04
// Interrupts
#define INT_SO 0x01
#define INT_WDH 0x02
#define INT_SF 0x04
#define INT_FNO 0x20
#define INT_RHSC 0x40
#define INT_MIE 0x80000000u
// Port status
#define PORT_CCS 0x01
#define PORT_PES 0x02
#define PORT_PSS 0x04
#define PORT_PRS 0x10
#define PORT_PPS 0x100
#define PORT_CSC 0x10000
#define PORT_PESC 0x20000
#define PORT_PSSC 0x40000
#define PORT_PRSC 0x100000
#define PORT_CHANGES 0x1F0000

// ED
#define ED_SKIP 0x4000
#define ED_ISO 0x8000
#define ED_HALTED 1
// TD
#define TD_ROUNDING 0x40000
#define CC_NO_ERROR 0
#define CC_STALL 4
#define CC_NOT_RESPONDING 5
#define CC_UNDERRUN 9

// Windows (mmiotrap.h): one for EDs/TDs/the HCCA, one for buffers.
#define W_DESCRIPTOR 0xFEFF4000u
#define W_BUFFER 0xFEFF5000u
#define RAM_END 0x08000000u

typedef struct { u32 flags, tail, head, next; } Ed;
typedef struct { u32 flags, buffer, next, end; } Td;

static u32 registers[R_END / 4];
static u32 status, enable, command;
static u32 frame;
static u32 done_head, done_countdown;  // retired TDs not yet written back; frames until they are (7: none due)
static u32 ports[PLAYERS];
static u32 reset_frames[PLAYERS];
static KDPC interrupt_dpc;
static bool started;
static u64 frame_due;  // KeQueryInterruptTime (100 ns) the next frame is due at (vohci_run)
static u64 frame_tsc, tsc_per_ms;  // the last frame's time stamp counter, and its count per ms (frame_catch_up)

static u64 read_tsc(void)
{
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (u64)hi << 32 | lo;
}
PKINTERRUPT volatile vohci_title_interrupt;
u32 vohci_stats[8];  // faults, frames, TDs, interrupts, stalls, unknown accesses, frames run by a register read, frames run to catch up with the clock

// --- title memory -----------------------------------------------------------

static bool readable(u32 address) { return address && address < RAM_END; }

static void read_words(u32 address, void *out, u32 words)
{
    const u32 *from = mmio_window(W_DESCRIPTOR, address);
    for (u32 i = 0; i < words; i++) ((u32 *)out)[i] = from[i];
}

static void write_word(u32 address, u32 value) { *(u32 *)mmio_window(W_DESCRIPTOR, address) = value; }

// Byte i of a TD's buffer: the buffer may cross into the page of its last byte.
static u32 buffer_address(const Td *td, u32 i)
{
    u32 offset = (td->buffer & 0xFFF) + i;
    return offset < 4096 ? td->buffer + i : (td->end & ~0xFFFu) + offset - 4096;
}

static u32 buffer_length(const Td *td)
{
    if (!td->buffer) return 0;
    if ((td->buffer ^ td->end) & ~0xFFFu) return 4096 - (td->buffer & 0xFFF) + (td->end & 0xFFF) + 1;
    return td->end - td->buffer + 1;
}

static void copy_from_buffer(const Td *td, u8 *out, u32 length)
{
    for (u32 i = 0; i < length; i++) out[i] = *(u8 *)mmio_window(W_BUFFER, buffer_address(td, i));
}

static void copy_to_buffer(const Td *td, const u8 *data, u32 length)
{
    for (u32 i = 0; i < length; i++) *(u8 *)mmio_window(W_BUFFER, buffer_address(td, i)) = data[i];
}

// --- the controller on each port -------------------------------------------

// What the title enumerates on a player port is an original Xbox controller
// ("Duke"): a 3-port hub with the gamepad on its port 1 (titles may refuse a
// function plugged straight into the box). The descriptors are the Duke's;
// the title's XID driver binds to interface class 0x58 subclass 0x42.
static const u8 pad_device[18] = {
    18, 1, 0x10, 0x01, 0, 0, 0, 8, 0x5E, 0x04, 0x02, 0x02, 0x00, 0x01, 0, 0, 0, 1,
};
static u8 pad_config[32] = {  // not const: vohci_fast_poll sets the intervals
    9, 2, 32, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 2, 0x58, 0x42, 0, 0,
    7, 5, 0x81, 3, 32, 0, 4,
    7, 5, 0x02, 3, 32, 0, 4,
};
static const u8 xid_descriptor[16] = {
    16, 0x42, 0x00, 0x01, 0x01, 0x01, 20, 6, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
static const u8 input_capabilities[20] = {
    0, 20, 0xFF, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
static const u8 output_capabilities[6] = { 0, 6, 0xFF, 0xFF, 0xFF, 0xFF };
static const u8 hub_device[18] = {
    18, 1, 0x10, 0x01, 9, 0, 0, 8, 0x5E, 0x04, 0x88, 0x02, 0x00, 0x01, 0, 0, 0, 1,
};
static const u8 hub_config[25] = {
    9, 2, 25, 0, 1, 1, 0, 0xE0, 50,
    9, 4, 0, 0, 1, 9, 0, 0, 0,
    7, 5, 0x81, 3, 1, 0, 255,
};
#define HUB_PORTS 3
static const u8 hub_descriptor[9] = { 9, 0x29, HUB_PORTS, 0x00, 0x00, 5, 0, 0, 0xFF };

/* The Xbox Live Communicator (voicepad), in the Duke's top slot (hub port 2,
 * as xemu has it): 045e:0283, two interfaces of class 0x78, each with one
 * isochronous endpoint polled every frame: 0x04 OUT the title's voice for
 * the headset, 0x85 IN the microphone; 16-bit mono at 8000-24000 Hz, set
 * with a vendor request (voice_setup). As xemu's usb-xblc and Ryzee119's
 * hawk (an STM32 Communicator) describe it. */
#define VOICE_PORT 1                // hub port 2
#define VOICE_OUT 4
#define VOICE_IN 5
#define VOICE_PACKET 48
static const u8 voice_device[18] = {
    18, 1, 0x10, 0x01, 0, 0, 0, 8, 0x5E, 0x04, 0x83, 0x02, 0x10, 0x01, 0, 0, 0, 1,
};
static const u8 voice_config[45] = {
    9, 2, 45, 0, 2, 1, 0, 0x80, 50,
    9, 4, 0, 0, 1, 0x78, 0, 0, 0,
    9, 5, VOICE_OUT, 5, VOICE_PACKET, 0, 1, 0, 0,
    9, 4, 1, 0, 1, 0x78, 0, 0, 0,
    9, 5, 0x80 | VOICE_IN, 5, VOICE_PACKET, 0, 1, 0, 0,
};
static const u16 voice_rates[5] = { 8000, 11025, 16000, 22050, 24000 };

// Hub port status (wPortStatus, wPortChange)
#define HP_CONNECTION 0x01
#define HP_ENABLE 0x02
#define HP_SUSPEND 0x04
#define HP_POWER 0x100
#define HC_CONNECTION 0x01
#define HC_RESET 0x10

typedef struct {
    u8 address, pending_address, configuration;
    u8 setup[8];
    u8 data[64];       // the control transfer's data stage
    u32 length, done;  // data stage length, bytes moved so far
    bool in;           // data stage direction
    bool stalled;
} Function;

enum { F_HUB, F_PAD, F_VOICE };

typedef struct {
    Function hub, pad, voice;
    u16 port_status[HUB_PORTS], port_change[HUB_PORTS];
    u32 delivered;     // report_serial the title has
    u32 rate;          // the Communicator's sample rate
    u32 mic_carry;     // rate * frames % 1000: when a frame takes one more sample
} Duke;

static Duke dukes[PLAYERS];
static bool voice_wanted[PLAYERS];  // a Communicator is in (vohci_communicator)

static void answer(Function *d, const u8 *data, u32 length, u32 asked)
{
    u32 n = length < asked ? length : asked;
    if (n > sizeof d->data) n = sizeof d->data;
    for (u32 i = 0; i < n; i++) d->data[i] = data[i];
    d->length = n;
}

// Requests every USB device answers.
static bool standard_request(Function *d, const u8 *device, const u8 *config, u32 config_length)
{
    const u8 *s = d->setup;
    u16 value = s[2] | s[3] << 8, length = s[6] | s[7] << 8;
    u8 zero[2] = { 0, 0 };
    switch (s[0] << 8 | s[1]) {
    case 0x8006:  // GET_DESCRIPTOR
        if (value >> 8 == 1) answer(d, device, 18, length);
        else if (value >> 8 == 2) answer(d, config, config_length, length);
        else d->stalled = true;  // no strings
        return true;
    case 0x0005: d->pending_address = value & 0x7F; return true;  // SET_ADDRESS, at the status stage
    case 0x0009: d->configuration = (u8)value; return true;
    case 0x8008: answer(d, &d->configuration, 1, length); return true;
    case 0x8000: case 0x8100: case 0x8200: answer(d, zero, 2, length); return true;  // GET_STATUS
    case 0x0001: case 0x0101: case 0x0201: case 0x0003: case 0x0103: case 0x0203: return true;  // features
    case 0x010B: return true;                                 // SET_INTERFACE
    case 0x810A: answer(d, zero, 1, length); return true;     // GET_INTERFACE
    }
    return false;
}

static void pad_setup(Function *d, int player)
{
    const u8 *s = d->setup;
    u16 value = s[2] | s[3] << 8, length = s[6] | s[7] << 8;
    if (standard_request(d, pad_device, pad_config, sizeof pad_config)) return;
    switch (s[0] << 8 | s[1]) {
    case 0xC106:  // XID descriptor
        if (value == 0x4200) answer(d, xid_descriptor, sizeof xid_descriptor, length);
        else d->stalled = true;
        return;
    case 0xC101:  // XID capabilities
        if (value == 0x0100) answer(d, input_capabilities, sizeof input_capabilities, length);
        else if (value == 0x0200) answer(d, output_capabilities, sizeof output_capabilities, length);
        else d->stalled = true;
        return;
    case 0xA101: {  // GET_REPORT
        u8 report[20];
        title_report(player, report);
        answer(d, report, 20, length);
        return;
    }
    case 0x2109: d->length = length < sizeof d->data ? length : sizeof d->data; return;  // SET_REPORT: data follows
    }
    d->stalled = true;
    vohci_stats[4]++;
}

static void reset_pad(int player)
{
    dukes[player].pad = (Function){ 0 };
    dukes[player].delivered = title_report(player, NULL) - 1;
}

static void reset_voice(int player)
{
    dukes[player].voice = (Function){ 0 };
    dukes[player].rate = 16000;  // what a real one starts at (hawk)
    dukes[player].mic_carry = 0;
    const USBPAD_VOICE *v = voice;
    if (v && voice_wanted[player]) v->rate(player, 16000);
}

/* The Communicator's requests: vendor, to an interface. wIndex 0 sets the
 * sample rate (wValue 0x100 | index into voice_rates), wIndex 1 the
 * automatic gain control (taken and ignored). */
static void voice_setup(Function *d, int player)
{
    const u8 *s = d->setup;
    u16 value = s[2] | s[3] << 8, index = s[4] | s[5] << 8;
    if (standard_request(d, voice_device, voice_config, sizeof voice_config)) return;
    if (s[0] == 0x41) {
        if (index == 0 && (value & 0x100)) {
            u32 i = value & 0xFF;
            dukes[player].rate = voice_rates[i < 5 ? i : 0];
            dukes[player].mic_carry = 0;
            const USBPAD_VOICE *v = voice;
            if (v) v->rate(player, dukes[player].rate);
            return;
        }
        if (index == 1) return;
    }
    d->stalled = true;
    vohci_stats[4]++;
}

// A hub port the title powered: the gamepad is always on port 1, a Communicator on port 2 when one is in.
static void hub_port_connect(Duke *duke, int player, u32 port)
{
    bool device = port == 0 || (port == VOICE_PORT && voice_wanted[player]);
    if (!(duke->port_status[port] & HP_POWER) || !device || (duke->port_status[port] & HP_CONNECTION)) return;
    duke->port_status[port] |= HP_CONNECTION;
    duke->port_change[port] |= HC_CONNECTION;
}

static void hub_setup(Function *d, int player)
{
    Duke *duke = &dukes[player];
    const u8 *s = d->setup;
    u16 value = s[2] | s[3] << 8, index = s[4] | s[5] << 8, length = s[6] | s[7] << 8;
    if (standard_request(d, hub_device, hub_config, sizeof hub_config)) return;
    u32 port = index - 1;
    bool port_ok = index >= 1 && index <= HUB_PORTS;
    switch (s[0] << 8 | s[1]) {
    case 0xA006: answer(d, hub_descriptor, sizeof hub_descriptor, length); return;  // hub descriptor
    case 0xA000: {                                                                 // hub status
        u8 zero[4] = { 0 };
        answer(d, zero, 4, length);
        return;
    }
    case 0x2001: case 0x2003: return;                                              // hub features
    case 0xA300:                                                                   // port status
        if (port_ok) {
            u8 status[4] = { (u8)duke->port_status[port], (u8)(duke->port_status[port] >> 8),
                             (u8)duke->port_change[port], (u8)(duke->port_change[port] >> 8) };
            answer(d, status, 4, length);
            return;
        }
        break;
    case 0x2303:  // SET_FEATURE (port)
        if (!port_ok) break;
        if (value == 8) {  // PORT_POWER
            duke->port_status[port] |= HP_POWER;
            hub_port_connect(duke, player, port);
        } else if (value == 4) {  // PORT_RESET: done at once
            if (duke->port_status[port] & HP_CONNECTION) {
                duke->port_status[port] |= HP_ENABLE;
                duke->port_change[port] |= HC_RESET;
                if (port == 0) reset_pad(player);
                else if (port == VOICE_PORT) reset_voice(player);
            }
        } else if (value == 2) {
            duke->port_status[port] |= HP_SUSPEND;
        }
        return;
    case 0x2301:  // CLEAR_FEATURE (port)
        if (!port_ok) break;
        if (value >= 16 && value <= 20) duke->port_change[port] &= ~(1u << (value - 16));
        else if (value == 1) duke->port_status[port] &= ~HP_ENABLE;
        else if (value == 2) duke->port_status[port] &= ~HP_SUSPEND;
        else if (value == 8) duke->port_status[port] &= ~(HP_POWER | HP_ENABLE | HP_CONNECTION);
        return;
    }
    d->stalled = true;
    vohci_stats[4]++;
}

static void take_rumble(int player, const u8 *data, u32 length)
{
    if (length < 6 || data[1] < 6) return;
    title_rumble(player, data);
}

enum { DONE, NAK, STALL, NO_RESPONSE };

// Endpoint 0 of a function.
static int control_transfer(Function *d, int which, int player, u32 pid, const Td *td, u32 *count)
{
    u32 length = buffer_length(td);
    if (pid == 0) {  // SETUP
        if (length != 8) return STALL;
        copy_from_buffer(td, d->setup, 8);
        *count = 8;
        d->in = d->setup[0] & 0x80;
        d->length = d->done = 0;
        d->stalled = false;
        if (which == F_HUB) hub_setup(d, player);
        else if (which == F_PAD) pad_setup(d, player);
        else voice_setup(d, player);
        return d->stalled ? STALL : DONE;
    }
    if (d->stalled) return STALL;
    bool in = pid == 2;
    if (in == d->in && d->done < d->length) {  // data stage
        u32 n = d->length - d->done;
        if (n > length) n = length;
        if (in) copy_to_buffer(td, d->data + d->done, n);
        else copy_from_buffer(td, d->data + d->done, n);
        d->done += n;
        *count = n;
        if (which == F_PAD && !in && d->done == d->length && d->setup[1] == 9) take_rumble(player, d->data, d->length);
        return DONE;
    }
    // the status stage
    if (d->setup[0] == 0 && d->setup[1] == 5) d->address = d->pending_address;
    return DONE;
}

static Function *function_of(Duke *duke, int which)
{
    return which == F_HUB ? &duke->hub : which == F_PAD ? &duke->pad : &duke->voice;
}

// One TD for a function of the controller on player's port. *count: bytes moved.
static int function_transfer(int player, int which, u32 endpoint, u32 pid, const Td *td, u32 *count)
{
    Duke *duke = &dukes[player];
    Function *d = function_of(duke, which);
    u32 length = buffer_length(td);
    *count = 0;
    if (endpoint == 0) return control_transfer(d, which, player, pid, td, count);
    if (d->configuration == 0 || which == F_VOICE) return STALL;  // the Communicator's endpoints are isochronous
    if (which == F_HUB) {
        if (endpoint != 1 || pid != 2) return STALL;
        u8 changed = 0;
        for (int p = 0; p < HUB_PORTS; p++)
            if (duke->port_change[p]) changed |= 2 << p;
        if (!changed) return NAK;
        if (length) copy_to_buffer(td, &changed, 1);
        *count = length ? 1 : 0;
        return DONE;
    }
    if (endpoint == 1 && pid == 2) {
        u8 report[20];
        u32 serial = title_report(player, report);
        if (serial == duke->delivered) return NAK;
        u32 n = length < 20 ? length : 20;
        copy_to_buffer(td, report, n);
        duke->delivered = serial;
        *count = n;
        return DONE;
    }
    if (endpoint == 2 && pid == 1) {
        u8 data[32];
        u32 n = length < sizeof data ? length : sizeof data;
        copy_from_buffer(td, data, n);
        take_rumble(player, data, n);
        *count = n;
        return DONE;
    }
    return STALL;
}

// The function answering address, if any: player's hub on an enabled root
// port, or the gamepad or Communicator behind it on an enabled hub port.
// *which: F_HUB, F_PAD or F_VOICE.
static int function_at(u32 address, int *which)
{
    for (int p = 0; p < PLAYERS; p++) {
        if (!(ports[p] & PORT_PES)) continue;
        Duke *duke = &dukes[p];
        if (duke->hub.address == address) {
            *which = F_HUB;
            return p;
        }
        if ((duke->port_status[0] & HP_ENABLE) && duke->pad.address == address) {
            *which = F_PAD;
            return p;
        }
        if ((duke->port_status[VOICE_PORT] & HP_ENABLE) && duke->voice.address == address) {
            *which = F_VOICE;
            return p;
        }
    }
    return -1;
}

static void reset_duke(int player)
{
    dukes[player] = (Duke){ 0 };
    dukes[player].delivered = title_report(player, NULL) - 1;
    dukes[player].rate = 16000;
}

// --- the schedule -----------------------------------------------------------

static void retire(u32 td_address, Td *td, u32 code, u32 count)
{
    u32 length = buffer_length(td);
    td->flags = (td->flags & 0x0FFFFFFF & ~(3u << 26)) | code << 28;
    if (count >= length || code != CC_NO_ERROR) td->buffer = count >= length ? 0 : buffer_address(td, count);
    else td->buffer = buffer_address(td, count);
    // A TD retired with an error halts its ED: the done queue goes back at once
    // whatever its delay (OHCI), so the driver can clean up and restart the ED.
    u32 delay = code != CC_NO_ERROR ? 0 : td->flags >> 21 & 7;
    write_word(td_address, td->flags);
    write_word(td_address + 4, td->buffer);
    write_word(td_address + 8, done_head);
    done_head = td_address;
    if (delay < done_countdown) done_countdown = delay;
    vohci_stats[2]++;
}

// --- isochronous: the Communicator ------------------------------------------

/* An isochronous TD (32 bytes): flags (starting frame in 0-15, delay
 * interrupt 21-23, frame count - 1 in 24-26, condition 28-31), the buffer's
 * first page, next TD, the buffer's last byte, then eight 16-bit offsets,
 * one per packet (bit 12: in the last byte's page, else the first's), which
 * become each packet's status word (condition 12-15, size 0-11). */
#define CC_DATA_OVERRUN 8

/* A place in a TD's buffer as an offset from the start of its first page:
 * 0-4095 there, 4096-8191 in the last byte's page. */
static u32 iso_offset(u16 offset) { return (offset & 0x1000 ? 4096 : 0) + (offset & 0xFFF); }

static void iso_copy(const u32 *td, u32 at, u8 *data, u32 length, bool to_title)
{
    for (u32 i = 0; i < length; i++, at++) {
        u32 a = at < 4096 ? (td[1] & ~0xFFFu) + at : (td[3] & ~0xFFFu) + at - 4096;
        u8 *p = mmio_window(W_BUFFER, a);
        if (to_title) *p = data[i];
        else data[i] = *p;
    }
}

static void retire_iso(u32 td_address, u32 flags, u32 code)
{
    flags = (flags & 0x0FFFFFFF) | code << 28;
    u32 delay = flags >> 21 & 7;
    write_word(td_address, flags);
    write_word(td_address + 8, done_head);
    done_head = td_address;
    if (delay < done_countdown) done_countdown = delay;
    vohci_stats[2]++;
}

/* One frame of an isochronous ED: the packet of its first TD that is due
 * this frame moves (OUT: the title's voice to the provider; IN: the
 * provider's microphone samples, rate / 1000 of them), and a TD whose last
 * packet went is retired. A TD already past its frames is retired as late. */
static void run_iso_ed(u32 ed_address, const Ed *ed)
{
    if (ed->flags & ED_SKIP || ed->head & ED_HALTED) return;
    u32 td_address = ed->head & ~0xFu;
    if (td_address == (ed->tail & ~0xFu) || !readable(td_address)) return;
    u32 td[8];
    read_words(td_address, td, 8);
    u32 sf = td[0] & 0xFFFF, fc = td[0] >> 24 & 7;
    int r = (short)(u16)((frame & 0xFFFF) - sf);
    if (r < 0) return;  // not yet
    u32 next = td[2] & ~0xFu;
    if (r > (int)fc) {
        retire_iso(td_address, td[0], CC_DATA_OVERRUN);
        write_word(ed_address + 8, next | (ed->head & 2));
        return;
    }
    u16 offset = (u16)(td[4 + r / 2] >> (16 * (r & 1)));
    u32 start = iso_offset(offset), end;  // end: one past the packet's last byte
    if (r < (int)fc) end = iso_offset((u16)(td[4 + (r + 1) / 2] >> (16 * ((r + 1) & 1))));
    else end = ((td[3] & ~0xFFFu) == (td[1] & ~0xFFFu) ? 0 : 4096) + (td[3] & 0xFFF) + 1;
    u32 size = end > start ? end - start : 0;
    if (size > 1023) size = 0;
    int which = F_PAD;
    int player = function_at(ed->flags & 0x7F, &which);
    u32 moved = 0, code = CC_NO_ERROR;
    u32 endpoint = ed->flags >> 7 & 0xF, direction = ed->flags >> 11 & 3;
    const USBPAD_VOICE *v = voice;
    if (player < 0 || which != F_VOICE || !dukes[player].voice.configuration) {
        code = CC_NOT_RESPONDING;
    } else if (endpoint == VOICE_OUT && direction == 1) {
        short samples[VOICE_PACKET / 2];
        u32 n = size < VOICE_PACKET ? size : VOICE_PACKET;
        iso_copy(td, start, (u8 *)samples, n & ~1u, false);
        if (v && n >= 2) v->speaker(player, samples, n / 2);
    } else if (endpoint == VOICE_IN && direction == 2) {
        Duke *duke = &dukes[player];
        duke->mic_carry += duke->rate;
        u32 want = duke->mic_carry / 1000;
        duke->mic_carry %= 1000;
        short samples[VOICE_PACKET / 2] = { 0 };
        if (want > VOICE_PACKET / 2) want = VOICE_PACKET / 2;
        if (want * 2 > size) want = size / 2;
        if (v) v->mic(player, samples, want);
        iso_copy(td, start, (u8 *)samples, want * 2, true);
        moved = want * 2;
    } else {
        code = CC_STALL;
    }
    // the packet's status word in place of its offset
    u32 word = 4 + r / 2, shift = 16 * (r & 1);
    td[word] = (td[word] & ~(0xFFFFu << shift)) | ((code << 12 | moved) << shift);
    write_word(td_address + 4 * word, td[word]);
    if (r == (int)fc) {
        retire_iso(td_address, td[0], CC_NO_ERROR);
        write_word(ed_address + 8, next | (ed->head & 2));
    }
}

// Runs up to limit TDs of one ED. Returns whether it had work.
static bool run_ed(u32 ed_address, u32 limit)
{
    Ed ed;
    read_words(ed_address, &ed, 4);
    if (ed.flags & (ED_SKIP | ED_ISO) || ed.head & ED_HALTED) return false;
    bool had_work = false;
    for (u32 n = 0; n < limit; n++) {
        u32 td_address = ed.head & ~0xFu;
        if (td_address == (ed.tail & ~0xFu) || !readable(td_address)) break;
        had_work = true;
        Td td;
        read_words(td_address, &td, 4);
        u32 direction = ed.flags >> 11 & 3;
        u32 pid = direction == 1 ? 1 : direction == 2 ? 2 : td.flags >> 19 & 3;
        u32 count = 0;
        int which = F_PAD;
        int player = function_at(ed.flags & 0x7F, &which);
        int result = player < 0 ? NO_RESPONSE : function_transfer(player, which, ed.flags >> 7 & 0xF, pid, &td, &count);
        if (result == NAK) break;
        u32 code = CC_NO_ERROR;
        bool halt = false;
        if (result == STALL) code = CC_STALL, halt = true;
        else if (result == NO_RESPONSE) code = CC_NOT_RESPONDING, halt = true;
        else if (pid == 2 && count < buffer_length(&td) && !(td.flags & TD_ROUNDING)) code = CC_UNDERRUN, halt = true;
        u32 next = td.next & ~0xFu;
        retire(td_address, &td, code, count);
        ed.head = next | (ed.head & 2) | (halt ? ED_HALTED : 0);
        write_word(ed_address + 8, ed.head);
        if (halt) break;
    }
    return had_work;
}

// Runs a list (control or bulk). Returns whether any ED had work.
static bool run_list(u32 head, u32 per_ed)
{
    bool work = false;
    u32 ed = head & ~0xFu;
    for (int count = 0; readable(ed) && count < 64; count++) {
        if (run_ed(ed, per_ed)) work = true;
        Ed e;
        read_words(ed, &e, 4);
        ed = e.next & ~0xFu;
    }
    return work;
}

static void update_interrupt(void)
{
    if ((enable & INT_MIE) && (status & enable & ~INT_MIE) && vohci_title_interrupt)
        KeInsertQueueDpc(&interrupt_dpc, NULL, NULL);
}

// The title's interrupt, from a DPC at the interrupt's own IRQL, as the real
// one would come (nothing of the title runs at or above it meanwhile).
static VOID NTAPI deliver_interrupt(PKDPC dpc, PVOID context, PVOID argument1, PVOID argument2)
{
    (void)dpc; (void)context; (void)argument1; (void)argument2;
    PKINTERRUPT interrupt = vohci_title_interrupt;
    if (!interrupt || !interrupt->ServiceRoutine) return;
    u32 saved = mmio_interrupts_off();
    bool pending = (enable & INT_MIE) && (status & enable & ~INT_MIE);
    mmio_interrupts_restore(saved);
    if (!pending) return;
    KIRQL old = KfRaiseIrql((KIRQL)interrupt->Irql);
    ((BOOLEAN(NTAPI *)(PKINTERRUPT, PVOID))interrupt->ServiceRoutine)(interrupt, interrupt->ServiceContext);
    KfLowerIrql(old);
    vohci_stats[3]++;
}

static void port_change(int p, u32 bits)
{
    ports[p] |= bits;
    status |= INT_RHSC;
}

// USBPAD_POLL1MS: the pad's endpoints ask to be polled every 1 ms, not 4 (the
// "controller overclock"). Before any title enumerates; a few games misbehave.
void vohci_fast_poll(void)
{
    pad_config[24] = 1;
    pad_config[31] = 1;
}

/* Not while the overlay has the title paused: it would find out about a pad that
 * went and one that came into the same port in one go afterwards, and some games
 * then keep the old one's handle and never read a pad again (Batman Begins,
 * 2026-12-30). As it is, the title's gamepad stays in, idle, and has the new
 * pad's buttons when the overlay closes; if there is none, it goes then. */
void vohci_ports_changed(void)
{
    if (muted) return;
    u32 saved = mmio_interrupts_off();
    for (int p = 0; p < PLAYERS; p++) {
        bool present = pads[p].present;
        if (present == !!(ports[p] & PORT_CCS)) continue;
        if (present) ports[p] |= PORT_CCS;
        else ports[p] &= ~(PORT_CCS | PORT_PES | PORT_PSS);
        port_change(p, PORT_CSC | (present ? 0 : PORT_PESC));
        reset_duke(p);
    }
    update_interrupt();
    mmio_interrupts_restore(saved);
}

// A Communicator goes in or out of player's top slot: the Duke's hub says so.
void vohci_communicator(int player, bool on)
{
    u32 saved = mmio_interrupts_off();
    voice_wanted[player] = on;
    Duke *duke = &dukes[player];
    if (on) {
        hub_port_connect(duke, player, VOICE_PORT);
        const USBPAD_VOICE *v = voice;
        if (v) v->rate(player, duke->rate ? duke->rate : 16000);
    } else if (duke->port_status[VOICE_PORT] & HP_CONNECTION) {
        duke->port_status[VOICE_PORT] &= ~(HP_CONNECTION | HP_ENABLE | HP_SUSPEND);
        duke->port_change[VOICE_PORT] |= HC_CONNECTION;
        duke->voice = (Function){ 0 };
    }
    mmio_interrupts_restore(saved);
}

bool vohci_communicator_in(int player) { return voice_wanted[player]; }

static void reset_model(void)
{
    for (u32 i = 0; i < R_END / 4; i++) registers[i] = 0;
    registers[R_FM_INTERVAL / 4] = 0x27782EDF;
    registers[R_LS_THRESHOLD / 4] = 0x628;
    registers[R_RH_A / 4] = 0x1200 | PLAYERS;
    status = enable = command = 0;
    done_head = 0;
    done_countdown = 7;
    for (int p = 0; p < PLAYERS; p++) {
        ports[p] = PORT_PPS | (pads[p].present ? PORT_CCS | PORT_CSC : 0);
        reset_frames[p] = 0;
        reset_duke(p);
    }
}

#define FRAME_TIME 10000  // 1 ms in 100 ns

static void vohci_frame(void)
{
    u32 saved = mmio_interrupts_off();
    frame_tsc = read_tsc();
    frame_due += FRAME_TIME;
    if (!tsc_per_ms) tsc_per_ms = (u64)KeQueryPerformanceFrequency() / 1000;
    if (!started) {
        KeInitializeDpc(&interrupt_dpc, deliver_interrupt, NULL);
        reset_model();
        started = true;
    }
    for (int p = 0; p < PLAYERS; p++) {
        if (reset_frames[p] && !--reset_frames[p]) {
            ports[p] &= ~PORT_PRS;
            if (ports[p] & PORT_CCS) ports[p] |= PORT_PES;
            port_change(p, PORT_PRSC);
            reset_duke(p);
        }
    }
    u32 control = registers[R_CONTROL / 4];
    u32 hcca = registers[R_HCCA / 4];
    if ((control & CONTROL_HCFS) == HCFS_OPERATIONAL && readable(hcca)) {
        frame++;
        vohci_stats[1]++;
        write_word(hcca + 0x80, frame & 0xFFFF);  // HccaFrameNumber, HccaPad1 = 0
        status |= INT_SF;
        if (!(frame & 0x7FFF)) status |= INT_FNO;
        if (control & CONTROL_PLE) {
            u32 ed;
            read_words(hcca + 4 * (frame & 31), &ed, 1);
            ed &= ~0xFu;
            for (int count = 0; readable(ed) && count < 64; count++) {
                Ed e;
                read_words(ed, &e, 4);
                if (!(e.flags & ED_ISO)) run_ed(ed, 1);
                else if (control & CONTROL_IE) run_iso_ed(ed, &e);  // (OHCI: they come last in the list)
                ed = e.next & ~0xFu;
            }
        }
        if ((control & CONTROL_CLE) && (command & COMMAND_CLF)) {
            if (!run_list(registers[R_CONTROL_HEAD / 4], 4)) command &= ~COMMAND_CLF;
        }
        if ((control & CONTROL_BLE) && (command & COMMAND_BLF)) {
            if (!run_list(registers[R_BULK_HEAD / 4], 4)) command &= ~COMMAND_BLF;
        }
        if (done_head) {
            if (done_countdown && done_countdown < 7) done_countdown--;
            if (done_countdown == 0 && !(status & INT_WDH)) {
                status |= INT_WDH;
                u32 others = status & enable & ~INT_WDH & ~INT_MIE;
                write_word(hcca + 0x84, done_head | (others ? 1 : 0));
                done_head = 0;
                done_countdown = 7;
            }
        }
    }
    update_interrupt();
    mmio_interrupts_restore(saved);
}


/* From the timer DPC: runs the frames that are due by the clock. A 1 ms timer
 * does not fire every ms (600 times a second on hardware), and a title counts
 * a Communicator's sound in frames, so one frame per call plays it with gaps.
 * Frames run by a waiting read count too. At most 4 a call; more than 32 ms
 * behind (or 4 ahead) starts over from now. */
void vohci_run(void)
{
    u64 now = KeQueryInterruptTime();
    if (now > frame_due + 32 * FRAME_TIME || frame_due > now + 4 * FRAME_TIME) frame_due = now;
    for (int i = 0; i < 4 && frame_due <= now; i++) {
        if (i) vohci_stats[7]++;
        vohci_frame();
    }
}

/* Frames run from the timer DPC, so a title that waits for the next frame
 * with interrupts off (reading HcFmNumber or HcInterruptStatus in a loop,
 * as a driver may while it takes an endpoint off the schedule) would wait
 * for ever: the real controller counts frames on its own. So a read of those
 * registers 2 ms or more after the last frame runs one itself. */
static void frame_catch_up(void)
{
    if (!started || !tsc_per_ms) return;
    if (read_tsc() - frame_tsc < 2 * tsc_per_ms) return;
    vohci_stats[6]++;
    vohci_frame();
}

// --- registers --------------------------------------------------------------

static u32 read_register(MmioFrame *f, u32 offset)
{
    (void)f;
    switch (offset) {
    case R_REVISION: return 0x10;
    case R_COMMAND: return command;
    case R_STATUS: frame_catch_up(); return status;
    case R_ENABLE:
    case R_DISABLE: return enable;
    case R_DONE_HEAD: return 0;
    case R_FM_REMAINING: frame_catch_up(); return (registers[R_FM_INTERVAL / 4] & 0x80000000u) | 0x1000;
    case R_FM_NUMBER: frame_catch_up(); return frame & 0xFFFF;
    case R_RH_A: return (registers[R_RH_A / 4] & ~0xFFu) | PLAYERS;
    case R_RH_STATUS: return 0;
    default:
        if (offset >= R_PORT && offset < R_END) return ports[(offset - R_PORT) / 4];
        return offset < R_END ? registers[offset / 4] : 0;
    }
}

static void write_port(int p, u32 value)
{
    u32 *port = &ports[p];
    *port &= ~(value & PORT_CHANGES);
    if (value & 0x01) *port &= ~PORT_PES;                          // ClearPortEnable
    if ((value & 0x02) && (*port & PORT_CCS)) *port |= PORT_PES;   // SetPortEnable
    if ((value & 0x04) && (*port & PORT_PES)) *port |= PORT_PSS;   // SetPortSuspend
    if (value & 0x08 && (*port & PORT_PSS)) {                      // ClearSuspendStatus
        *port &= ~PORT_PSS;
        port_change(p, PORT_PSSC);
    }
    if ((value & 0x10) && (*port & PORT_CCS)) {                    // SetPortReset: done 10 frames later
        *port |= PORT_PRS;
        reset_frames[p] = 10;
    }
}

static void write_register(MmioFrame *f, u32 offset, u32 value)
{
    (void)f;
    switch (offset) {
    case R_COMMAND:
        if (value & COMMAND_HCR) {
            reset_model();
            return;
        }
        command |= value & (COMMAND_CLF | COMMAND_BLF);
        return;
    case R_STATUS: status &= ~value; break;
    case R_ENABLE: enable |= value; break;
    case R_DISABLE: enable &= ~value; break;
    case R_RH_STATUS: return;
    case R_REVISION:
    case R_DONE_HEAD:
    case R_FM_REMAINING:
    case R_FM_NUMBER:
        return;
    default:
        if (offset >= R_PORT && offset < R_END) {
            write_port((offset - R_PORT) / 4, value);
            break;
        }
        if (offset < R_END) registers[offset / 4] = value;
        if (offset == R_HCCA) registers[offset / 4] = value & ~0xFFu;
        return;
    }
    update_interrupt();
}

int __cdecl vohci_fault(MmioFrame *f)
{
    u32 address;
    __asm__ volatile("mov %%cr2, %0" : "=r"(address));
    u32 offset = address - USB0;
    if (offset >= 4096) return 0;
    if (!started) {
        KeInitializeDpc(&interrupt_dpc, deliver_interrupt, NULL);
        reset_model();
        started = true;
    }
    int done = mmio_emulate(f, offset, read_register, write_register);
    if (done < 0) vohci_stats[5]++;
    if (done <= 0) return 0;
    vohci_stats[0]++;
    return 1;
}
