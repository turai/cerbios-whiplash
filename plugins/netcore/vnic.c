// Virtual NIC: lets the title's own network stack (the XDK's nicx driver,
// linked into every title) run while netcore keeps the real NIC for its plugins (netiso).
//
// The NIC's register page (0xFEF00000) is made not present; netcore reaches
// the chip through an alias page. Every register access the title makes
// faults, and the page-fault hook below emulates it:
// - code in the title (EIP below 0x80000000) gets a model of the controller
//   (the forcedeth layout, docs/xdk-nic-driver.md): its transmit kicks send
//   its frames through the shared ring, received frames that are not claimed (netiso: its UDP port) land in
//   its receive ring, and its interrupt is raised by calling its service
//   routine (captured by netcore's KeConnectInterrupt hook);
// - kernel code (PhyInitialize, PhyGetLinkState) is passed through to the chip.
// Nothing else is changed: the page tables and IDT are rebuilt by every
// kernel init, so this is undone by the next quick reboot.
//
// Locking: one CPU, so the rings and this model are touched only with
// interrupts off (the page fault arrives through an interrupt gate).
#include <xboxkrnl/xboxkrnl.h>
#include "nic.h"
#include "../mmiotrap.h"

#define NIC_PHYSICAL 0xFEF00000u
#define NIC_ALIAS 0xFEF01000u  // nothing is decoded there; the NIC's BAR is 1 KB
#define BAR_SIZE 0x400

// forcedeth interrupt bits, as the XDK driver enables them (mask 0x5F)
#define IRQ_RX 0x02
#define IRQ_RX_NOBUF 0x04
#define IRQ_TX_OK 0x10
#define IRQ_LINK 0x40  // the driver reads the link again (PhyGetLinkState) and starts over if it changed

#define OWNED (1u << 31)
#define LAST_PACKET (1u << 16)
#define LENGTH_MINUS_ONE 0xFFFF
#define RX_LENGTH 0x3FFF
#define MAX_FRAME 1514

#define R_IRQ_STATUS 0x000
#define R_IRQ_MASK 0x004
#define R_TX_STATUS 0x088
#define R_RX_CONTROL 0x094
#define R_RX_STATUS 0x098
#define R_TX_RING 0x100
#define R_RX_RING 0x104
#define R_RING_SIZES 0x108
#define R_TX_RX_CONTROL 0x144
#define R_MII_FIRST 0x180  // MII, adapter control and the PHY access registers (0x190, 0x194 in
#define R_MII_END 0x198    // the kernel's PHY code): the PHY, shared, passed through

typedef struct { volatile u32 address, flags_length; } Descriptor;

static u32 registers[BAR_SIZE / 4];  // what the title last wrote
static u32 status;                   // the model's interrupt status
static u32 tx_next, rx_next;         // the controller's place in the title's rings
static int installed;
static void *old_page_fault;
static KDPC interrupt_dpc;
PKINTERRUPT volatile vnic_title_interrupt;
VNIC_STATS vnic;

// The title's rings and buffers are given by physical address, and its packet
// buffers are ordinary memory, not mapped at 0x80000000 | physical (the first
// xemu run faulted there, inside the page fault handler). So they are reached
// through a window: the top pages of the NIC's page table, which nothing
// decodes (the NIC's BAR is 1 KB), mapped as cached RAM. Interrupts off only.
#define WINDOW 0xFEFFC000u  // two pages for a buffer, one for a descriptor (mmiotrap.h)

static void *map_page(u32 slot, u32 address) { return mmio_window(WINDOW + slot * 4096, address); }

// A buffer of up to 4 KB, which may cross one page boundary.
static void *physical(u32 address)
{
    if (address >= 0x08000000u) return NULL;
    map_page(1, address + 4096);
    return map_page(0, address);
}

static Descriptor *ring(u32 base_register, u32 index)
{
    u32 address = registers[base_register / 4];
    if (!address || address >= 0x08000000u || address & 7) return NULL;
    return map_page(2, address + index * sizeof(Descriptor));
}

static u32 tx_count(void) { return (registers[R_RING_SIZES / 4] & 0xFFFF) + 1; }
static u32 rx_count(void) { return (registers[R_RING_SIZES / 4] >> 16) + 1; }

static void raise_interrupt(u32 bits)
{
    status |= bits;
    if (status & registers[R_IRQ_MASK / 4]) KeInsertQueueDpc(&interrupt_dpc, NULL, NULL);
}

// The title's interrupt, delivered from a DPC at the interrupt's own IRQL, as
// the real one would be (nothing of the title runs at or above it meanwhile).
static VOID NTAPI deliver_interrupt(PKDPC dpc, PVOID context, PVOID argument1, PVOID argument2)
{
    (void)dpc; (void)context; (void)argument1; (void)argument2;
    PKINTERRUPT interrupt = vnic_title_interrupt;
    if (!interrupt || !interrupt->ServiceRoutine) return;
    u32 flags = interrupts_off();
    u32 pending = status & registers[R_IRQ_MASK / 4];
    interrupts_restore(flags);
    if (!pending) return;
    KIRQL old = KfRaiseIrql((KIRQL)interrupt->Irql);
    ((BOOLEAN(NTAPI *)(PKINTERRUPT, PVOID))interrupt->ServiceRoutine)(interrupt, interrupt->ServiceContext);
    KfLowerIrql(old);
    vnic.interrupts++;
}

static u32 last_rx_us, last_tx_us;

// The longest pause between frames, and how many were over 1 s.
static void note_gap(u32 *last, u32 *max_ms, u32 *over_1s)
{
    u32 now = now_us(), gap_ms = (now - *last) / 1000;
    if (*last && gap_ms > *max_ms) *max_ms = gap_ms;
    if (*last && gap_ms >= 1000) (*over_1s)++;
    *last = now;
}

// The title kicked its transmitter: sends what its ring holds.
static void transmit(void)
{
    static u8 frame[MAX_FRAME];
    u32 length = 0, count = tx_count(), taken = 0;
    for (u32 n = 0; n < count; n++) {
        Descriptor *d = ring(R_TX_RING, tx_next);
        if (!d) return;
        u32 flags = d->flags_length;
        if (!(flags & OWNED)) break;
        u32 part = (flags & LENGTH_MINUS_ONE) + 1;
        const u8 *buffer = physical(d->address);
        if (buffer && length + part <= MAX_FRAME) {
            for (u32 i = 0; i < part; i++) frame[length + i] = buffer[i];
            length += part;
        } else {
            length = MAX_FRAME + 1;  // too long or nowhere: drop the whole frame
        }
        if (flags & LAST_PACKET) {
            if (length <= MAX_FRAME && !nic_send_locked(frame, length)) {
                ip_title_sent(frame, length);
                vnic.tx_frames++;
                vnic.tx_bytes += length;
                note_gap(&last_tx_us, &vnic.tx_gap_max_ms, &vnic.tx_gaps_1s);
            }
            else vnic.tx_dropped++;
            length = 0;
        }
        d->flags_length = flags & ~OWNED;  // done, no error bits
        tx_next = (tx_next + 1) % count;
        taken++;
    }
    // Only when something went: Halo 2's DPC loops while the status is nonzero
    // and kicks on every pass, so a kick that raised it anyway never ended.
    if (taken) raise_interrupt(IRQ_TX_OK);
}

int vnic_present(void) { return installed; }

void vnic_link_up(void)
{
    u32 flags = interrupts_off();
    if (installed) raise_interrupt(IRQ_LINK);
    interrupts_restore(flags);
}

int vnic_receiving(void)
{
    return installed && registers[R_RX_CONTROL / 4] & 1 && registers[R_RX_RING / 4];
}

// A received frame that is not claimed (interrupts off). flags is the real
// receive descriptor's: same controller, so the title gets it unchanged.
void vnic_receive(const u8 *frame, u32 flags, int by_reader)
{
    if (!vnic_receiving()) return;
    Descriptor *d = ring(R_RX_RING, rx_next);
    if (!d) return;
    u32 armed = d->flags_length;
    if (!(armed & OWNED)) {
        vnic.rx_no_buffer++;
        raise_interrupt(IRQ_RX_NOBUF);
        return;
    }
    u32 length = flags & RX_LENGTH;
    u8 *buffer = physical(d->address);
    if (!buffer || length > (armed & LENGTH_MINUS_ONE) + 1) {
        vnic.rx_dropped++;
        return;
    }
    for (u32 i = 0; i < length; i++) buffer[i] = frame[i];
    d->flags_length = flags & ~OWNED;
    rx_next = (rx_next + 1) % rx_count();
    vnic.rx_frames++;
    vnic.rx_bytes += length;
    if (by_reader) vnic.rx_by_reader++;
    u32 delay = now_us() - nic_interrupt_us;
    if (delay > vnic.rx_delay_max_us) vnic.rx_delay_max_us = delay;
    if (delay > 10000) vnic.rx_delay_10ms++;
    note_gap(&last_rx_us, &vnic.rx_gap_max_ms, &vnic.rx_gaps_1s);
    raise_interrupt(IRQ_RX);
}

static u32 read_register(u32 offset)
{
    switch (offset) {
    case R_IRQ_STATUS: return status;
    case R_TX_STATUS:
    case R_RX_STATUS:
    case R_TX_RX_CONTROL: return 0x08;  // idle (forcedeth NVREG_TXRXCTL_IDLE): Halo 2 polls for it after a stop
    default: return registers[offset / 4];
    }
}

static void write_register(u32 offset, u32 value)
{
    switch (offset) {
    case R_IRQ_STATUS:
        status &= ~value;  // write 1 to clear
        raise_interrupt(0);
        return;
    case R_IRQ_MASK:
        registers[offset / 4] = value;
        raise_interrupt(0);
        return;
    case R_TX_RING:
    case R_RX_RING:
    case R_RING_SIZES:
        registers[offset / 4] = value;
        tx_next = rx_next = 0;
        return;
    case R_RX_CONTROL:
        registers[offset / 4] = value;
        if (value & 1) nic_arm_frames();  // frames for the title arrive on the real interrupt
        return;
    case R_TX_RX_CONTROL:
        if (value & 0x10) {
            tx_next = rx_next = 0;
            status = 0;
            vnic.resets++;
        }
        if (value & 1) transmit();
        return;
    default:
        registers[offset / 4] = value;
    }
}

// Register accesses: the title's go to the model, the kernel's (PhyInitialize,
// PhyGetLinkState) and anyone's MII and PHY registers to the chip.
static bool to_chip(MmioFrame *f, u32 word) { return f->eip >= 0x80000000u || (word >= R_MII_FIRST && word < R_MII_END); }

static u32 fault_read(MmioFrame *f, u32 word)
{
    return to_chip(f, word) ? *(volatile u32 *)(NIC_ALIAS + word) : read_register(word);
}

static void fault_write(MmioFrame *f, u32 word, u32 value)
{
    if (to_chip(f, word)) *(volatile u32 *)(NIC_ALIAS + word) = value;
    else write_register(word, value);
}

int __cdecl vnic_fault(MmioFrame *f)
{
    u32 address;
    __asm__ volatile("mov %%cr2, %0" : "=r"(address));
    u32 offset = address - NIC_PHYSICAL;
    if (offset >= BAR_SIZE) return 0;
    bool kernel = to_chip(f, offset & ~3u);
    int done = mmio_emulate(f, offset, fault_read, fault_write);
    if (done < 0) vnic.unknown++;
    if (done <= 0) return 0;
    if (kernel) vnic.passed++;
    else vnic.emulated++;
    return 1;
}

MMIO_PAGE_FAULT_STUB(page_fault, NIC_PHYSICAL, vnic_fault, old_page_fault)

// Splits the NIC's large page into 4 KB pages (or uses the table another
// plugin made), traps the NIC's page, adds the alias, and hooks the page
// fault. Returns 0, or why it did not.
int vnic_install(void)
{
    if (installed) return 0;
    int result = mmio_table();
    if (result) return result;
    KeInitializeDpc(&interrupt_dpc, deliver_interrupt, NULL);
    u32 saved = interrupts_off();
    if (mmio_hook_page_fault(page_fault, &old_page_fault)) {
        interrupts_restore(saved);
        return 2;
    }
    nic_use_registers((volatile u8 *)NIC_ALIAS);
    mmio_trap_page(NIC_PHYSICAL, NIC_ALIAS);
    installed = 1;
    interrupts_restore(saved);
    return 0;
}
