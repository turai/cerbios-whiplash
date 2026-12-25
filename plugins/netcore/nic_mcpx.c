#include <xboxkrnl/xboxkrnl.h>
#include "nic.h"

// The chip at 0xFEF00000, or its alias once the virtual NIC took that page.
static volatile u8 *nic_base = (volatile u8 *)0xFEF00000u;
void nic_use_registers(volatile u8 *base) { nic_base = base; }
#define REGISTER(offset) (*(volatile u32 *)(nic_base + (offset)))

#define IRQ_STATUS       REGISTER(0x000)
#define IRQ_MASK         REGISTER(0x004)
#define IRQ_OTHER        REGISTER(0x008)
#define MISC1            REGISTER(0x080)
#define TX_CONTROL       REGISTER(0x084)
#define TX_STATUS        REGISTER(0x088)
#define PACKET_FILTER    REGISTER(0x08C)
#define OFFLOAD          REGISTER(0x090)
#define RX_CONTROL       REGISTER(0x094)
#define RX_STATUS        REGISTER(0x098)
#define RANDOM_SEED      REGISTER(0x09C)
#define TX_DEFERRAL      REGISTER(0x0A0)
#define RX_DEFERRAL      REGISTER(0x0A4)
#define MAC_LOW          REGISTER(0x0A8)
#define MAC_HIGH         REGISTER(0x0AC)
#define MULTICAST_ADDR_A REGISTER(0x0B0)
#define MULTICAST_ADDR_B REGISTER(0x0B4)
#define MULTICAST_MASK_A REGISTER(0x0B8)
#define MULTICAST_MASK_B REGISTER(0x0BC)
#define TX_RING          REGISTER(0x100)
#define RX_RING          REGISTER(0x104)
#define RING_SIZES       REGISTER(0x108)
#define RING_UNKNOWN     REGISTER(0x10C)
#define LINK_SPEED       REGISTER(0x110)
#define POLL_A           REGISTER(0x13C)
#define POLL_B           REGISTER(0x140)
#define TX_RX_CONTROL    REGISTER(0x144)

#define TX_RX_KICK  0x01
#define TX_RX_RESET 0x10

// Receive done or receive error, and out of receive buffers. The mask is
// one-shot (on_interrupt), so the last one does not stay asserted while nobody
// drains the ring.
#define IRQ_FRAMES 0x03
#define IRQ_RX_NOBUF 0x04

// 0: no NIC interrupt; the reader sleeps a tick between looks at the ring
// (about 5.4 MB/s against 7.9 with the interrupt). Turned off once to test a
// video wobble, which proved to be the 1.0 test console's power delivery.
#define USE_NIC_INTERRUPT 1

#define TX_COUNT 32
#define RX_COUNT 128  // more than a full request window, so replies never wait for a buffer
#define BUFFER_SIZE 2048
#define MAX_FRAME 1514

#define OWNED_BY_NIC (1u << 31)
#define TX_LAST_PACKET (1u << 16)
// Status the NIC writes back into a sent descriptor (forcedeth's v1 layout:
// retry count 20-23, deferred 26, carrier lost 27, late collision 28,
// underflow 29, error 30).
#define TX_RETRIES (0xFu << 20)
#define TX_ERROR (1u << 30)
#define TX_STATUS_BITS 0x7FFE0000u
#define RX_VALID (1u << 16)
#define RX_ERROR (1u << 30)
#define RX_LENGTH_MASK 0x3FFF
#define RX_ARMED (OWNED_BY_NIC | 0x7FD)

#define EEPROM_ETHERNET_ADDRESS 0x101

typedef struct { volatile u32 address, flags_length; } Descriptor;

static u8 *memory;
static u32 memory_physical;
static Descriptor *tx_ring, *rx_ring;
static u8 *tx_buffers, *rx_buffers;
static u32 tx_next, rx_next;
static u8 mac_address[6];
static int running;
static u32 ticks_per_us = 733;
static ULONG link_state;
static u16 udp_port;  // the claimed port: datagrams to it are left in the ring for nic_udp_recv
NIC_STATS nic_stats = { .vnic_result = -1 };
#define RX_MISSED (1u << 17)  // forcedeth NV_RX_MISSEDFRAME: the NIC lost a frame before this one
static volatile u32 seen_status;  // status bits taken by the interrupt routine
volatile u32 nic_interrupt_us;

static bool owns_controller(void)
{
    nic_stats.register_reads += 2;
    return TX_RING == memory_physical && RX_RING == memory_physical + TX_COUNT * sizeof(Descriptor);
}

void nic_mac(u8 mac[6])
{
    for (int i = 0; i < 6; i++) mac[i] = mac_address[i];
}

static u32 divide64(u64 value, u32 divisor)
{
    u32 high = (u32)(value >> 32) % divisor, low = (u32)value, quotient, remainder;
    __asm__("divl %4" : "=a"(quotient), "=d"(remainder) : "a"(low), "d"(high), "rm"(divisor));
    return quotient;
}

u32 now_us(void) { return divide64(KeQueryPerformanceCounter(), ticks_per_us); }
u32 now_ms(void) { return divide64(KeQueryInterruptTime(), 10000); }  // not KeTickCount: the overlay sets it back

// The performance counter's rate is not the CPU clock: read it, or every
// timeout runs hundreds of times too long.
void nic_timer_init(void)
{
    u64 frequency = KeQueryPerformanceFrequency();
    if (frequency >= 1000000) ticks_per_us = divide64(frequency, 1000000);
}

// Copies four bytes at a time. Frame data is a full ring buffer per frame, so
// this is most of the CPU a read costs.
static void move(void *destination, const void *source, u32 length)
{
    u32 dwords = length >> 2, bytes = length & 3;
    __asm__ volatile("cld; rep movsl; mov %3, %%ecx; rep movsb"
                     : "+D"(destination), "+S"(source), "+c"(dwords)
                     : "r"(bytes)
                     : "memory");
}

// The NIC interrupt, owned by netcore: its service routine acknowledges the NIC
// and queues a DPC, which wakes the reader waiting for frames. A reader thus
// sleeps until a frame lands, using no CPU meanwhile, the way a DMA read would.
static KINTERRUPT interrupt;
static KDPC frames_dpc;
static KEVENT frames_arrived;
static bool interrupt_connected;
static BOOLEAN (NTAPI *connect_interrupt_fn)(PKINTERRUPT);

static BOOLEAN NTAPI on_interrupt(PKINTERRUPT self, PVOID context)
{
    (void)self; (void)context;
    nic_stats.register_reads++;
    u32 status = IRQ_STATUS;
    if (!status) return FALSE;
    IRQ_MASK = 0;  // one-shot: the next wait arms it again
    seen_status |= status;
    nic_interrupt_us = now_us();
    IRQ_STATUS = status;
    KeInsertQueueDpc(&frames_dpc, NULL, NULL);
    return TRUE;
}

static void drain_for_title(void);

static u32 frames_mask(void) { return IRQ_FRAMES | IRQ_RX_NOBUF; }

static VOID NTAPI on_frames(PKDPC dpc, PVOID context, PVOID argument1, PVOID argument2)
{
    (void)dpc; (void)context; (void)argument1; (void)argument2;
    KeSetEvent(&frames_arrived, 0, FALSE);
    if (vnic_receiving()) {
        drain_for_title();
        // A full ring stops the receiver until told to go on, which otherwise only
        // a resend of netiso's did: the title heard nothing meanwhile (Halo 2's
        // lobby lost the other console's game now and then).
        nic_restart_if_starved();
        IRQ_MASK = frames_mask();  // the title expects frames at any time, not only during reads
    }
}

void nic_use_interrupt(BOOLEAN (NTAPI *connect)(PKINTERRUPT)) { connect_interrupt_fn = connect; }
int nic_owns_interrupt(void) { return interrupt_connected; }

// A sent frame the NIC still owns. Frame `sequence` (nic_stats.tx_sent before its send)
// sits in descriptor sequence % TX_COUNT until TX_COUNT more are sent, which
// nic_send allows only once the NIC is done with it.
int nic_frame_pending(u32 sequence)
{
    if (nic_stats.tx_sent - sequence > TX_COUNT || nic_stats.tx_sent == sequence) return 0;
    return (tx_ring[sequence % TX_COUNT].flags_length & OWNED_BY_NIC) != 0;
}

// After 2 ms with no frame in, any frame still in the transmit ring was kicked
// at least that long ago, where one takes ~0.1 ms to go out: the kick was
// missed. Kicks it again.
static void kick_stalled_transmit(void)
{
    for (int i = 0; i < TX_COUNT; i++) {
        if (tx_ring[i].flags_length & OWNED_BY_NIC) {
            nic_stats.tx_stalls++;
            TX_RX_CONTROL = TX_RX_KICK;
            return;
        }
    }
}

static void connect_interrupt(void)
{
    if (!USE_NIC_INTERRUPT) return;
    if (interrupt_connected || !connect_interrupt_fn) return;
    KIRQL irql;
    ULONG vector = HalGetInterruptVector(NIC_BUS_LEVEL, &irql);
    KeInitializeDpc(&frames_dpc, on_frames, NULL);
    KeInitializeEvent(&frames_arrived, SynchronizationEvent, FALSE);
    KeInitializeInterrupt(&interrupt, on_interrupt, NULL, vector, irql, LevelSensitive, FALSE);
    interrupt_connected = connect_interrupt_fn(&interrupt);
}

// Waits for frames: on the interrupt where netcore owns it, else by sleeping a
// tick. Never by yielding: the reader thread runs at real-time priority, where
// a yield gives the title's threads nothing. At raised IRQL (no waiting
// possible) just pauses a little.
void wait_for_frames(void)
{
    if (KeGetCurrentIrql() > APC_LEVEL) {
        KeStallExecutionProcessor(10);
    } else if (interrupt_connected) {
        // Armed only while someone waits, so the NIC never interrupts between
        // reads. A frame that landed before arming still raises it: the status
        // bit stays set until acknowledged.
        LARGE_INTEGER timeout = { .QuadPart = -20000 };  // 2 ms, in case one is missed
        // A receiver out of buffers hears nothing until told to go on: here, with
        // the ring just emptied, not at the first resend 25 ms later.
        if (seen_status & IRQ_RX_NOBUF) nic_restart_if_starved();
        IRQ_MASK = frames_mask();
        nic_stats.frame_waits++;
        u32 start = now_us();
        if (KeWaitForSingleObject(&frames_arrived, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
            nic_stats.frame_timeouts++;
            kick_stalled_transmit();
        }
        nic_stats.waited_us += now_us() - start;
    } else {
        LARGE_INTEGER tick = { .QuadPart = -10000 };  // 1 ms
        KeDelayExecutionThread(KernelMode, FALSE, &tick);
    }
}

int nic_up(void) { return running; }
u32 nic_link(void) { return link_state; }

static bool allocate_rings(void)
{
    u32 descriptors = (TX_COUNT + RX_COUNT) * sizeof(Descriptor);
    if (!memory) {
        // Cached, as the XDK's own NIC driver allocates it (protection 4): the
        // NIC's DMA is cache-coherent, and uncached memory makes every CPU read
        // of a frame a bus transaction (~1 KB per frame, read byte by byte, was
        // enough to use the whole CPU at 3.6 MB/s).
        memory =MmAllocateContiguousMemoryEx(descriptors + (TX_COUNT + RX_COUNT) * BUFFER_SIZE, 0, 0x03FFFFFF, 0,
                                              PAGE_READWRITE);
        if (!memory) return false;
        memory_physical = (u32)MmGetPhysicalAddress(memory);
        tx_ring = (Descriptor *)memory;
        rx_ring = tx_ring + TX_COUNT;
        tx_buffers = memory + descriptors;
        rx_buffers = tx_buffers + TX_COUNT * BUFFER_SIZE;
    }

    for (int i = 0; i < TX_COUNT; i++)
        tx_ring[i] = (Descriptor){ memory_physical + descriptors + i * BUFFER_SIZE, 0 };
    for (int i = 0; i < RX_COUNT; i++)
        rx_ring[i] = (Descriptor){ memory_physical + descriptors + (TX_COUNT + i) * BUFFER_SIZE, RX_ARMED };
    tx_next = rx_next = 0;
    return true;
}

static ULONG wait_for_link(void)
{
    PhyInitialize(FALSE, NULL);
    ULONG link = 0;
    for (int i = 0; i < 300; i++) {
        link = PhyGetLinkState(TRUE);
        if (link & XNET_ETHERNET_LINK_ACTIVE) break;
        KeStallExecutionProcessor(10000);
    }
    return link;
}

static void program_controller(ULONG link)
{
    TX_RX_CONTROL = TX_RX_RESET;
    KeStallExecutionProcessor(20);
    TX_RX_CONTROL = 0;

    IRQ_MASK = 0;
    IRQ_STATUS = 0xFFFFFFFF;
    IRQ_OTHER = 0;
    TX_CONTROL = 0;
    RX_CONTROL = 0;
    TX_STATUS = TX_STATUS;
    RX_STATUS = RX_STATUS;

    MISC1 = link & XNET_ETHERNET_LINK_FULL_DUPLEX ? 0x3B0F3C : 0x3B0F3E;
    PACKET_FILTER = 0x7F0020;
    OFFLOAD = 0x5EE;
    RANDOM_SEED = (u32)KeQueryPerformanceCounter() & 0xFFFF;
    TX_DEFERRAL = 0x16070F;
    RX_DEFERRAL = 0x16;

    MAC_LOW = mac_address[0] | mac_address[1] << 8 | mac_address[2] << 16 | (u32)mac_address[3] << 24;
    MAC_HIGH = mac_address[4] | mac_address[5] << 8;
    MULTICAST_ADDR_A = 0xFFFFFFFF;
    MULTICAST_ADDR_B = 0xFFFF;
    MULTICAST_MASK_A = 0xFFFFFFFF;
    MULTICAST_MASK_B = 0xFFFF;

    TX_RING = memory_physical;
    RX_RING = memory_physical + TX_COUNT * sizeof(Descriptor);
    RING_SIZES = (RX_COUNT - 1) << 16 | (TX_COUNT - 1);
    RING_UNKNOWN = 0;
    POLL_A = 0x300010;
    POLL_B = 0x300010;
    LINK_SPEED = 0x10000 | (link & XNET_ETHERNET_LINK_100MBPS ? 100 : 1000);

    TX_CONTROL = 1;
    RX_CONTROL = 1;
}

void nic_share(void)
{
    if (nic_stats.vnic_result < 0) nic_stats.vnic_result = vnic_install();
}

int nic_init(void)
{
    if (running) {
        if (owns_controller()) return 0;
        // The title's own network stack (XNetStartup) reset the NIC onto its
        // rings: take it back. The title's networking stops; the disc doesn't.
        allocate_rings();
        program_controller(link_state);
        nic_stats.reclaims++;
        return 0;
    }

    nic_timer_init();
    ULONG type, length;
    if (!NT_SUCCESS(ExQueryNonVolatileSetting(EEPROM_ETHERNET_ADDRESS, &type, mac_address, 6, &length))) {
        DbgPrint("netcore: no MAC address in EEPROM\n");
        return -1;
    }
    if (!allocate_rings()) return -1;
    // Before the link: PhyInitialize then already reaches the chip through the
    // page-fault hook, as the title's calls to it will.
    nic_share();

    ULONG link = wait_for_link();
    if (!(link & XNET_ETHERNET_LINK_ACTIVE)) {
        DbgPrint("netcore: no Ethernet link\n");
        return -1;
    }

    ip_start(mac_address, (u32)KeQueryPerformanceCounter());
    link_state = link;
    program_controller(link);
    running = 1;
    connect_interrupt();
    // A title that started before the link (nic_share) is listening already.
    if (vnic_receiving()) nic_arm_frames();
    vnic_link_up();

    const u8 *m = mac_address;
    DbgPrint("netcore: NIC up, %s %s duplex, MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
             link & XNET_ETHERNET_LINK_100MBPS ? "100M" : "10M",
             link & XNET_ETHERNET_LINK_FULL_DUPLEX ? "full" : "half",
             m[0], m[1], m[2], m[3], m[4], m[5]);
    return 0;
}

void nic_stop(void)
{
    if (!running) return;
    IRQ_MASK = 0;
    if (interrupt_connected) KeDisconnectInterrupt(&interrupt);
    interrupt_connected = false;
    TX_CONTROL = 0;
    RX_CONTROL = 0;
    TX_RX_CONTROL = TX_RX_RESET;
    KeStallExecutionProcessor(20);
    TX_RX_CONTROL = 0;
    TX_RING = 0;
    RX_RING = 0;
    running = 0;
}

int nic_send_locked(const void *frame, u32 length)
{
    if (!running || length > MAX_FRAME) return -1;

    Descriptor *d = &tx_ring[tx_next];
    for (int i = 0; d->flags_length & OWNED_BY_NIC; i++) {
        if (i > 2000) {
            nic_stats.tx_failures++;
            return -1;
        }
        KeStallExecutionProcessor(1);
    }

    u32 done = d->flags_length;  // the last frame sent from this descriptor, if any
    if (done & TX_LAST_PACKET) {
        nic_stats.tx_status |= done & TX_STATUS_BITS;
        if (done & TX_ERROR) nic_stats.tx_errors++;
        if (done & TX_RETRIES) nic_stats.tx_retried++;
    }

    u8 *buffer = tx_buffers + tx_next * BUFFER_SIZE;
    const u8 *source = frame;
    move(buffer, source, length);
    nic_stats.tx_bytes += length;

    d->flags_length = OWNED_BY_NIC | TX_LAST_PACKET | (length - 1);
    tx_next = (tx_next + 1) % TX_COUNT;
    nic_stats.tx_sent++;
    TX_RX_CONTROL = TX_RX_KICK;
    return 0;
}

// The title's frames go out of the same ring (from the virtual NIC, with
// interrupts off), so every plugin's sends do too.
int nic_send(const void *frame, u32 length)
{
    u32 flags = interrupts_off();
    int result = nic_send_locked(frame, length);
    interrupts_restore(flags);
    return result;
}

// A receiver that ran out of buffers stays stopped until told to go on: the
// XDK's driver (NicProcessDpc) writes 2 to TX_RX_CONTROL when it sees
// RX_NOBUF. Called only when a request went unanswered, not on every poll:
// reading a NIC register stalls until the NIC answers, and frequent reads
// are the suspect for the video wobble.
void nic_restart_if_starved(void)
{
    if (!running) return;
    nic_stats.register_reads++;
    u32 status = IRQ_STATUS | seen_status;
    if (!(status & IRQ_RX_NOBUF)) return;
    seen_status &= ~IRQ_RX_NOBUF;
    IRQ_STATUS = IRQ_RX_NOBUF;
    TX_RX_CONTROL = 2;
    nic_stats.rx_restarts++;
}

static volatile int reading;  // the claimant has a request out (nic_reading)

void nic_arm_frames(void)
{
    if (running && interrupt_connected) IRQ_MASK = frames_mask();
}

// Takes the descriptor at the ring's head: hands it back to the NIC and
// moves on. Interrupts off.
static void rearm_head(void)
{
    rx_ring[rx_next].flags_length = RX_ARMED;
    rx_next = (rx_next + 1) % RX_COUNT;
}

// The NIC can end up one descriptor behind the reader (why is not known; seen
// with bursts of answers). Each frame then lies unseen until the next one, and
// the one put behind the head stays there for a whole turn of the ring, where
// the NIC finds the descriptor in use and runs out of buffers: 3222 frames lost
// in one run, 0 with this (2026-12-22). The sign: the descriptor behind the
// head, armed when the head left it, holds a frame while the head's is still
// the NIC's. The head goes back to it. Interrupts off.
static bool step_back(void)
{
    u32 previous = (rx_next + RX_COUNT - 1) % RX_COUNT;
    if (rx_ring[previous].flags_length & OWNED_BY_NIC) return false;
    rx_next = previous;
    nic_stats.rx_resyncs++;
    return true;
}

void nic_claim_udp(u16 port)
{
    udp_port = port;
    udp_claim(port);
}

void nic_listen(u16 port, UDP_HEARD heard)
{
    u32 flags = interrupts_off();
    udp_listen(port, heard);
    interrupts_restore(flags);
}

int nic_udp_send_from(u16 port, const NET_PEER *to, const void *data, u32 length)
{
    u32 flags = interrupts_off();
    int result = udp_put(to, port, data, length);
    interrupts_restore(flags);
    return result;
}

int nic_udp_send(const NET_PEER *to, const void *data, u32 length) { return nic_udp_send_from(udp_port, to, data, length); }

// Takes in received frames that are not claimed: ip.c's (ARP, DHCP) and the
// title's. Stops at a claimed frame while its claimant is reading, which the
// reader takes; one that arrives while nobody reads is a late answer and is
// dropped.
static void drain_for_title(void)
{
    u32 flags = interrupts_off();
    for (int n = 0; n < RX_COUNT; n++) {
        u32 status = rx_ring[rx_next].flags_length;
        if (status & OWNED_BY_NIC) {
            if (step_back()) continue;
            break;
        }
        const u8 *buffer = rx_buffers + rx_next * BUFFER_SIZE;
        u32 length = status & RX_LENGTH_MASK;
        bool good = status & RX_VALID && !(status & RX_ERROR) && length >= 14 && length <= MAX_FRAME + 4;
        if (good && udp_claimed(buffer, length) >= 0) {
            if (reading) break;  // taken by nic_udp_recv, which counts it
            nic_stats.rx_bytes += length;
        } else if (good) {
            nic_stats.rx_bytes += length;
            if (!ip_input(buffer, length)) vnic_receive(buffer, status, 0);
        }
        rearm_head();
    }
    interrupts_restore(flags);
}

void nic_reading(int busy)
{
    reading = busy;
    // Claimed frames left at the head would hold back the title's: let the DPC drop them.
    if (!busy && vnic_receiving() && interrupt_connected) KeInsertQueueDpc(&frames_dpc, NULL, NULL);
}

void nic_drain(void)
{
    if (running) drain_for_title();
}

// The data of the next datagram to the claimed port, its length, or 0. Other
// frames met on the way go to ip.c and the title. data NULL drops the claimed
// ones too.
int nic_udp_recv(NET_PEER *from, void *data, u32 capacity)
{
    if (!running) return 0;

    u32 flags = interrupts_off();
    int result = 0;
    while (!result) {
        u32 status = rx_ring[rx_next].flags_length;
        if (status & OWNED_BY_NIC) {
            if (step_back()) continue;
            break;
        }

        u32 length = status & RX_LENGTH_MASK;
        const u8 *buffer = rx_buffers + rx_next * BUFFER_SIZE;
        if (status & RX_MISSED) nic_stats.rx_missed++;
        if (!(status & RX_VALID) || status & RX_ERROR || length < 14 || length > MAX_FRAME + 4) {
            nic_stats.rx_dropped++;
            nic_stats.rx_drop_flags |= status & ~RX_LENGTH_MASK;
        } else {
            nic_stats.rx_bytes += length;
            int size = udp_claimed(buffer, length);
            if (size < 0) {
                if (!ip_input(buffer, length)) vnic_receive(buffer, status, 1);
            } else if (data && (u32)size <= capacity) {
                // Both 2 bytes past a dword: aligned from there on.
                u32 head = size < 2 ? (u32)size : 2;
                move(data, buffer + UDP_HEADERS, head);
                move((u8 *)data + head, buffer + UDP_HEADERS + head, (u32)size - head);
                udp_from(buffer, from);
                result = size;
            }
        }
        rearm_head();
    }
    interrupts_restore(flags);
    return result;
}
